// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * provider_macos.c - the provider `rdmany` on macOS: the system side of
 * its glue (rdmany_sys.h), where no kernel RDMA core exists.
 *
 * The verbs library is rdma-core's own, ported with a small Darwin layer
 * (<infiniband/darwin.h>): this file stands for the kernel. It lists the
 * devices (one per cable position, from the walk of the I/O registry that the
 * Mac half of the Thunderbolt link already does, or from the engine's
 * simulated cable), answers the "files" the library reads under a device,
 * makes every object in the process, and does what the kernel's core does for
 * free on Linux:
 *
 *   transitions   a queue pair's moves and the attributes each requires and
 *                 allows are checked here (rdmany_moves, datagram queue
 *                 pairs' included), as the kernel's core checks them before
 *                 rdmany_tb records them, and so is the privilege of a
 *                 controlled QKey (RDMANY_PRIVILEGED_QKEY stands for the
 *                 system's mode)
 *   use counts    a domain is not deallocated while a region, a queue pair
 *                 or an address handle holds it, nor a queue while a queue
 *                 pair does (EBUSY); max_qp, max_mr and max_ah are held per
 *                 device, in the process
 *   a dead process  nothing of this file outlives the process: records, keys
 *                 and the device list are process memory. What the process
 *                 holds of a cable is the engine's link, a user client of the
 *                 kernel extension rdmany_tb per lane, and the extension
 *                 releases the lane when its client closes or the process
 *                 dies: it removes every mapping of the process, tears the
 *                 lane down, or parks it when frames are pending, or when it
 *                 is kept (RDMANY_TB_KEEP), for the next claim
 *                 (tb_link_macos.c)
 *   pinned memory  nothing is pinned at registration on a Mac: a region is a
 *                 record, and the engine reads and writes caller memory from
 *                 the process. Each region is bounded as rdmany_tb bounds one
 *                 (RDMANY_REG_MAX) and keys are bounded by the engine's table;
 *                 the per-user limit on locked memory is not consulted. The
 *                 only memory wired for a controller is the extension's
 *                 (ring mode with zero copy, RDMANY_LINK_ZC): at most
 *                 TBK_MAX_REGS registrations per link in tb_link_macos.c, and
 *                 whatever the extension itself enforces
 *   events        there is no interrupt. The glue's helper thread (one per
 *                 cable link, about once a millisecond) runs the progress of
 *                 a queue that was armed, and when a completion waits in it
 *                 has this file put one event on the queue's channel
 *                 (rdmany_sys_cq_event): a record written to the Darwin
 *                 layer's socket pair (verbs_darwin_comp_event), which the
 *                 application's ibv_get_cq_event() reads. The glue has one
 *                 put from the application's own ibv_modify_qp or
 *                 ibv_post_recv too, when that call makes it hold a flush
 *                 completion for an armed queue whose context has no
 *                 engine. What the kernel does with a queue's events is done
 *                 with the glue's counts (rdmany_sys.h): the layer's reader
 *                 asks the glue's table of live queues before the library
 *                 follows a record's pointer (rdmany_darwin_ops,
 *                 comp_event_alive), a destruction drops the queue's
 *                 records not yet read (rdmany_sys_destroy_cq,
 *                 verbs_darwin_comp_close), and the glue waits for the
 *                 events read to be acknowledged
 *                 (rdmany_sys_cq_waits_for_acks answers 0). What remains
 *                 unlike the kernel, a channel descriptor the application
 *                 closes itself, is <infiniband/darwin.h>'s to say. The
 *                 asynchronous events of queue pairs and shared receive
 *                 queues (LAST_WQE_REACHED, the affiliated errors,
 *                 SRQ_LIMIT_REACHED), which the glue raises for the engine,
 *                 are checked here as rdmany_tb checks them, put on the
 *                 context's asynchronous descriptor
 *                 (verbs_darwin_async_event), counted as read by the layer's
 *                 reader (async_event_alive), dropped unread at the object's
 *                 destruction (verbs_darwin_async_close), and the destruction
 *                 waits until those read are acknowledged, as
 *                 ibv_cmd_destroy_qp() and ibv_cmd_destroy_srq() wait on the
 *                 kernel's count (struct rdmany_aev)
 *
 * Locks, outermost first (g_obj_lock says why): the glue's context lock and
 * g_ev_lock, g_obj_lock, the Darwin layer's lock, the glue's g_evc_lock or
 * this file's g_aev_lock.
 *
 * Devices. Real cables when RDMANY_SIM is unset; simulated cable ends, and no
 * real cable, when it is set (the engine's own front decides the same way:
 * rdmany_backend_default, rdmany/engine/verbs_front.c). A real cable's device is named
 * after its port, rdma_<enX>, enX being the network interface the I/O
 * Registry shows below its host router (rdmany_port_darwin.h): the name stock
 * exo derives and JACCL opens. Where the registry does not say, rdmany<N>, N
 * the cable's position in the order both ends compute, with a line. A
 * simulated end is rdmany<N>, N its place in RDMANY_SIM's list of ports,
 * with no line. RDMANY_DEVICE_NAMES=position names every device rdmany<N>;
 * a map there names cables by their domain UUIDs (rdmany_names.h). The
 * modalias is "rdmany:tb" (what rdmany_tb's
 * devices say on Linux) or "rdmany:sim". Listing and querying open nothing:
 * the cable is touched only when the engine's link opens, when a queue pair is
 * given its peer (provider.c).
 *
 * Lanes. The engine's link on a cable opens two ring pairs by default where
 * the extension offers the cable two (channels 0 and 1), and the peer's lane
 * word decides what is used (lanes
 * by peer): toward another Mac the second is let go before anything crosses
 * it; toward an AMD host (its rings add) it is held for the peer to send on,
 * this end's own data staying on the first. One lane where the extension
 * offers one or the second cannot be claimed (a line says why); one by asking
 * (RDMANY_LANES=-); a second lane never opens on another cable than the
 * first's (rdmany_sys_backend says how).
 *
 * Joined devices. RDMANY_JOIN_DEVICES=rdmany1,rdmany2 makes the cables of
 * those devices one link (the glue, rdmany_join.h), for a Mac with two cables
 * to one host: the stripe over each cable's lanes, this end's data on each
 * cable's first lane. The glue ranks the cables by the key this file gives it
 * (rdmany_sys_cable_facts): the Mac link's own key, so the order is the
 * devices' order here and the one a Linux end computes from the same UUIDs.
 *
 * Identifiers, the same kind as rdmany_tb gives (its ibdev.c): GID 0 is this
 * host's link-local address, GID 1 a synthetic IPv4-mapped address in
 * 169.254/16 for this cable position, GIDs 2 and 3 zero, all of type
 * "IB/RoCE v1" on an Ethernet link layer; the LID is the end of the cable plus
 * one (1 or 2, the lower domain UUID first), which is what the engine at the
 * other end reads when the GID is not one of its own forms; the node GUID is
 * this end and position's own. A peer finds this host by the LID, whatever
 * it runs: the Linux provider (with or without routing, rdmany_dest_node) or
 * today's Mac library (peer_port_of in rdmany/engine/verbs_front.c). A simulated cable's
 * LID is its end plus one as well, whichever two ports it joins, while the
 * simulated link names the other end by its port: without routing the
 * provider needs no LID there (its peer is the other end of the cable,
 * rdmany_sys_context_init), but a peer that reads a port out of the LID finds
 * the right one only on a simulated cable between ports 1 and 2.
 *
 * Designated addresses. A program may pick its device by the local address of
 * a connection it made over another network, where the link has no IP
 * interface of its own. On Linux root writes that address to the device's
 * `designated` attribute; here the process's environment gives it, read once:
 *   RDMANY_DESIGNATED=[<device>=]<a.b.c.d>[,[<device>=]<a.b.c.d>...]
 * An entry with no device name is for every device of the process. A device's
 * entries fill its GIDs 1, 2 and 3 in the order given, as ::ffff:a.b.c.d (GID 1
 * is the synthetic address until one is designated, as on Linux). An entry
 * that names a device the process does not list designates nothing: said in
 * one line at the process's first listing (desig_look).
 */
#include <config.h>

#include <endian.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* RDMANY_APPLE_LINK (rdma-core/macos/build-provider.sh, off by default): the build also carries the link over Apple's own
 * RDMA. The release's plain build does not: everything of that link in this file is between such lines, and the
 * library then has one link on a Mac, our extension's (rdmany_maclink.h, rdmany_maclink_plain). */
#ifdef RDMANY_APPLE_LINK
#include "tblink_apple_scan.h"
#include "rdmany/ucdev.h"
#else
#include <IOKit/kext/KextManager.h>
#include "rdmany_tb-macos-abi.h"	/* RTBM_BUNDLE_ID: the extension's bundle identifier */
#endif
#include "rdmany_maclink.h"

#include <infiniband/driver.h>
#include <infiniband/darwin.h>

#include "rdmany/glue.h"
#include "rdmany_bridge.h"
#include "rdmany_names.h"
#include "rdmany_port_darwin.h"
#include "rdmany_sys.h"
#include "tb_link_macos_scan.h"

/* the engine's back ends: over the rdmany_tb extension, and over the simulated cable */
extern const struct rdmany_backend_ops rdmany_backend_tb, rdmany_backend_tb_lanes, rdmany_backend_tb_route;
#ifdef RDMANY_APPLE_LINK
extern const struct rdmany_backend_ops rdmany_backend_tbuc;	/* a cable carried by Apple's own RDMA (tblink_uc.c) */
#endif
extern const struct rdmany_backend_ops rdmany_backend_sim, rdmany_backend_sim_lanes, rdmany_backend_sim_route;

/* What rdmany_tb answers on Linux (rdmany-abi.h, ibdev.c, main.c), where it is a property of the
 * provider: the same limits on both systems. */
#define RDMANY_FW_VER		"0.2.0"			/* RDMANY_VERSION of provider.c, which query_device reports */
#define RDMANY_GIDS		4			/* RDMANY_TB_GID_TBL_LEN */
#define RDMANY_MAX_QP		1024
#define RDMANY_MAX_CQ		4096
#define RDMANY_MAX_MR		4096
#define RDMANY_MAX_AH		16384			/* RDMANY_TB_MAX_AH: address handles of a device */
#define RDMANY_MAX_SRQ		1024			/* RDMANY_TB_MAX_SRQ: shared receive queues of a device */
#define RDMANY_MAX_CQE		(1 << 20)
#define RDMANY_MAX_PD		65536
#define RDMANY_REG_MAX		(1024ull << 20)		/* rdmany_tb's reg_max_mb, its default */
#define RDMANY_PHYS_LINK_UP	5
#define RDMANY_PHYS_DISABLED	3
#define RDMANY_WIDTH_4X		2			/* what rdmany_tb reports for 40 Gb/s (two 20 Gb/s lanes) */
#define RDMANY_SPEED_QDR	4

#define RDMANY_KEYS		16384			/* a region key's index is below this: the engine's table (RDMANY_VERBS_MAX_MRS) */
_Static_assert(RDMANY_KEYS == 1u << (32 - RDMANY_VERBS_KEY_SHIFT), "a region key's index and tag do not fill 32 bits");
#define RDMANY_MAX_DEVS		16
#define RDMANY_SPEC_MAX		64			/* a link's name: the engine's RDMANY_SPEC_MAX (rdmany/backend.h) */
#define RDMANY_ROUTE_MAX	4			/* the route layer's cables (RDMANY_ROUTE_MAX_CABLES) */
#define RDMANY_MAX_OBJS		(1u << 20)
#define RDMANY_FNV		0xcbf29ce484222325ull

/* ---- where a device is ------------------------------------------------------------------- */

/* A cable end as the walk of the registry (or the simulation's variables) describes it. */
struct rdmany_where {
	int sim;			/* a simulated cable end (link_sim.c), else a cable of the rdmany_tb extension */
	unsigned int index;		/* N of rdmany<N> */
	unsigned int end;		/* 1 or 2: which end of the cable this host is */
	unsigned int cable_id;		/* the cable's name byte, as the link gives it to the engine */
	unsigned int port, peer;	/* simulated: this end's port number and the other end's */
	unsigned int second;		/* the extension offers the cable's second ring pair; not part of the identity */
	unsigned int apple;		/* the cable is carried by Apple's own RDMA over Thunderbolt (the device rdma_<bsd>
					 * of Apple's library, under the engine's link tblink_uc.c), not by an extension of
					 * ours: RDMANY_MAC_LINK. Part of the identity */
	unsigned int self;		/* the far end is another port of this same Mac (a cable from it to itself): the two
					 * ends of such a link meet by files, not over the cable's interface */
	char bsd[24];			/* Apple's RDMA: the network interface of the cable's port ("en2") */
	char key[TBLINK_KEXT_KEY_MAX];	/* the cable's key, "<lower domain UUID>|<higher>" exactly as the Mac link's scan
					 * writes it (tbk_scan: its list's order, its name byte's hash); simulated:
					 * "sim:<lower port>|<higher port>", ten digits each, which both ends compute alike */
	char far[TBLINK_KEXT_UUID_MAX];		/* the far end: its domain UUID; simulated: "sim port <peer>" */
};

/*
 * A cable position: a device's provider_data. Records are never freed, so that a device's provider_data
 * stays valid for as long as the library may hold the device (darwin.h asks until the next listing; a context
 * opened on a device that went away still reads its record). Immutable once made, but for `second`.
 */
struct rdmany_pos {
	struct rdmany_pos *next;
	struct rdmany_where w;
	unsigned int second;		/* as the last walk found it: a listing, or the cable's open (atomic) */
	uint64_t host;			/* GID 0's interface identifier, the system image GUID */
	uint64_t guid;			/* node GUID, host order */
	uint8_t gid[RDMANY_GIDS][16];
	char name[IBV_SYSFS_NAME_MAX];
	char spec[RDMANY_SPEC_MAX];	/* the link's name for the cable: "<index>", or the simulated port; over Apple's
					 * RDMA "rdma_<bsd>:<end>:<name byte>:<the key's hash>:<f|u>" (tblink_uc.c) */
	unsigned int nqps;		/* queue pairs made on this device in this process (RDMANY_MAX_QP); g_obj_lock's */
	unsigned int nmrs;		/* regions registered on this device in this process (RDMANY_MAX_MR); g_obj_lock's */
	unsigned int nahs;		/* address handles made on this device in this process (RDMANY_MAX_AH); g_obj_lock's */
	unsigned int nsrqs;		/* shared receive queues made on this device in this process (RDMANY_MAX_SRQ);
					 * g_obj_lock's */
};

static pthread_mutex_t g_pos_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rdmany_pos *g_pos;

/* The engine's simulation, as link_sim.c reads it, taken once: a process is simulated or not from its start,
 * and rdmany_sys_route_cables may rewrite RDMANY_SIM's list of ports for the route layer. */
static struct {
	int on;
	char dir[200];
	unsigned int port[RDMANY_MAX_DEVS], group[RDMANY_MAX_DEVS];
	int nport, ngroup;
} g_sim;
static pthread_once_t g_sim_once = PTHREAD_ONCE_INIT;

static uint8_t g_host_uuid[16];
static pthread_once_t g_host_once = PTHREAD_ONCE_INIT;

static uint64_t rdmany_hash(uint64_t h, const void *data, size_t len)
{
	const uint8_t *p = data;

	while (len--)
		h = (h ^ *p++) * 0x100000001b3ull;	/* FNV-1a, as rdmany_tb's rdmanyk_hash */
	return h;
}

/* This Mac's own identifier, as rdmany_tb takes the machine's where the firmware gives one: the same on every
 * device of the host. */
static void host_init(void)
{
	struct timespec limit = { 1, 0 };
	char name[256] = "";

	if (!gethostuuid(g_host_uuid, &limit))
		return;
	gethostname(name, sizeof(name) - 1);
	uint64_t h = rdmany_hash(RDMANY_FNV, name, strlen(name));
	memcpy(g_host_uuid, &h, sizeof(h));
}

static int parse_list(const char *v, unsigned int *out, int max)
{
	int n = 0;

	while (v && *v && n < max) {
		char *e;
		unsigned long x = strtoul(v, &e, 0);

		if (e == v)
			break;
		out[n++] = (unsigned int)x;
		v = *e == ',' ? e + 1 : e;
	}
	return n;
}

/*   RDMANY_SIM=<directory>:<port>[,<port>...]   the ends this process holds
 *   RDMANY_SIM_GROUP=a,b[,c,d...]               the cables: a with b, c with d (default 1,2) */
static void sim_config(void)
{
	const char *v = getenv("RDMANY_SIM"), *colon, *g;
	size_t n;

	if (!v || !*v)
		return;
	g_sim.on = 1;
	colon = strrchr(v, ':');
	n = colon ? (size_t)(colon - v) : strlen(v);
	if (n >= sizeof(g_sim.dir))
		n = sizeof(g_sim.dir) - 1;
	memcpy(g_sim.dir, v, n);
	g_sim.dir[n] = 0;
	g_sim.nport = parse_list(colon ? colon + 1 : "", g_sim.port, RDMANY_MAX_DEVS);
	g = getenv("RDMANY_SIM_GROUP");
	g_sim.ngroup = parse_list(g && *g ? g : "1,2", g_sim.group, RDMANY_MAX_DEVS);
}

static int simulated(void)
{
	pthread_once(&g_sim_once, sim_config);
	return g_sim.on;
}

/* The other end of the simulated cable of `port`, and the cable's number (link_sim.c's cable_of). */
static int sim_cable(unsigned int port, unsigned int *peer, unsigned int *cable)
{
	for (int i = 0; i < g_sim.ngroup; i++) {
		if (g_sim.group[i] != port)
			continue;
		if ((i ^ 1) >= g_sim.ngroup)
			return -1;
		*peer = g_sim.group[i ^ 1];
		*cable = (unsigned int)i / 2;
		return 0;
	}
	return -1;
}

/*
 * Which link carries a cable to another Mac (RDMANY_MAC_LINK; the rule is rdmany_maclink.h's, tested without a Mac).
 * In the release's plain build (without RDMANY_APPLE_LINK), only our kernel extension's link is compiled: unset, empty
 * or `kext` uses it, `auto` and `apple` are refused with one line (no device), and Apple's own RDMA over Thunderbolt
 * comes in an update (see rdmany_maclink_plain below). When built with RDMANY_APPLE_LINK:
 *   auto    (the default) on a Mac where a kernel extension of ours is loaded: our extension's rings, for the
 *           cables it serves, and nothing else: Apple's library is never opened there. On a Mac where none is
 *           loaded (never installed, or kept out by System Integrity Protection): Apple's own RDMA over Thunderbolt
 *           (macOS 26.2 and later, Thunderbolt 5 Macs, `rdma_ctl enable`), which needs no extension of ours. That
 *           link is experimental (run on one Mac cabled to itself, not yet between two Macs): one line says so,
 *           once per process, when auto takes it by itself;
 *   kext    our extension's rings only;
 *   apple   Apple's RDMA only, also where our extension serves the cable.
 * The two ends of a cable must run the same link (the wire differs), and auto cannot see the far end's choice: a
 * Mac with our extension loaded that faces a Mac without it is set to apple (the far end's link says so after a few
 * seconds of hearing nothing: tblink_uc.c; the end on the rings says and opens nothing for it). Apple's link is
 * offered only where Apple's device for the cable's port (rdma_<interface>) is active, which it is not toward a host
 * that does not speak Apple's protocol (a Linux host), and where the port's IP interface has an address, which
 * Apple's kernel needs to connect a queue pair (the engine's design notes, section 31). A cable Apple's link cannot carry
 * gets one line that says why, once per cable: when the setting asks for Apple's link, and under auto on a Mac that
 * has Apple's RDMA devices (on a Mac with none, and no extension of ours, nothing is listed and nothing is said, as
 * before).
 */
static int g_mac_link;		/* RDMANY_MACLINK_* (rdmany_maclink.h, which holds the rule and is tested without a Mac) */
static pthread_once_t g_mac_link_once = PTHREAD_ONCE_INIT;

#ifdef RDMANY_APPLE_LINK
static void mac_link_config(void)
{
	const char *v = getenv("RDMANY_MAC_LINK");

	g_mac_link = rdmany_maclink_parse(v);
	if (g_mac_link < 0) {
		fprintf(stderr, "rdmany: RDMANY_MAC_LINK=%s is not auto, kext or apple: taken as auto\n", v);
		g_mac_link = RDMANY_MACLINK_AUTO;
	}
}

/* Why Apple's RDMA cannot carry this cable now; NULL when it can. */
static const char *apple_cannot(const struct tblink_apple_cable *a, const struct ucdev_info *info, int ninfo)
{
	static _Thread_local char why[320];
	char name[UCDEV_NAME_MAX];

	if (!a->bsd[0])
		return "its port has no Thunderbolt IP interface";
	if (!ucdev_verbs_library()) {
		snprintf(why, sizeof(why), "Apple's verbs library cannot be opened (%s)", ucdev_verbs_why());
		return why;
	}
	snprintf(name, sizeof(name), "rdma_%s", a->bsd);
	for (int i = 0; i < ninfo; i++) {
		if (strcmp(info[i].name, name))
			continue;
		if (!info[i].active) {
			snprintf(why, sizeof(why), "Apple's device %s is not active: the far end does not speak Apple's RDMA over "
				 "Thunderbolt (not a Mac with it enabled), or the link is not up", name);
			return why;
		}
		if ((info[i].caps & UCDEV_CAP_GRH) && !info[i].addrs) {
			snprintf(why, sizeof(why), "the interface %s of Apple's device %s is down or has no address, and Apple's "
				 "RDMA connects a queue pair only through it (give the Thunderbolt port a network service of its "
				 "own, outside any bridge)", a->bsd, name);
			return why;
		}
		return NULL;
	}
	snprintf(why, sizeof(why), "Apple's RDMA has no device %s (is it enabled? rdma_ctl status; it needs macOS 26.2 and a "
		 "Thunderbolt 5 Mac)", name);
	return why;
}

/* Said once per cable end: when Apple's link was asked for; under auto (on a Mac with no extension of ours: the
 * only case that asks) when this Mac has devices of Apple's RDMA at all (`have`), so that a Mac with neither says
 * nothing, as before; and when debugging is on. */
static void apple_say(const struct tblink_apple_cable *a, const char *why, int have)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static char said[RDMANY_MAX_DEVS][TBLINK_APPLE_KEY_MAX + 4];
	static int nsaid;
	const char *dbg = getenv("RDMANY_DEBUG");
	char id[TBLINK_APPLE_KEY_MAX + 4];

	if (g_mac_link != RDMANY_MACLINK_APPLE && !have && !(dbg && atoi(dbg)))
		return;
	snprintf(id, sizeof(id), "%s/%u", a->key, a->end);
	pthread_mutex_lock(&lock);
	for (int i = 0; i < nsaid; i++)
		if (!strcmp(said[i], id)) {
			pthread_mutex_unlock(&lock);
			return;
		}
	if (nsaid < RDMANY_MAX_DEVS)
		snprintf(said[nsaid++], sizeof(said[0]), "%s", id);
	pthread_mutex_unlock(&lock);
	fprintf(stderr, "rdmany: the cable toward %s%s (interface %s) is not offered over Apple's RDMA: %s\n", a->peer,
		a->self ? ", this Mac itself" : "", a->bsd[0] ? a->bsd : "none", why);
}

/* What a listing knows of Apple's side: the registry's cables, and Apple's devices once one had to be asked about
 * (ninfo -1: not yet: Apple's library is opened only then). */
struct apple_ask {
	struct tblink_apple_cable a[RDMANY_MAX_DEVS];
	struct ucdev_info info[RDMANY_MAX_DEVS];
	int ninfo;
};

/* rdmany_maclink_merge's question: can Apple's RDMA carry the registry's cable i now? */
static int apple_usable(int i, void *arg)
{
	struct apple_ask *ask = arg;
	const char *why;

	if (ask->ninfo < 0) {
		/* under the gate of the links' opens (tblink_uc.c): the listing opens and closes each device */
		ask->ninfo = rdmany_link_uc_dev_list(ask->info, RDMANY_MAX_DEVS);
		if (ask->ninfo > RDMANY_MAX_DEVS)
			ask->ninfo = RDMANY_MAX_DEVS;
		if (ask->ninfo < 0)
			ask->ninfo = 0;
	}
	why = apple_cannot(&ask->a[i], ask->info, ask->ninfo);
	if (why)
		apple_say(&ask->a[i], why, ask->ninfo > 0);
	return !why;
}

/* Said once per process, when auto took Apple's link by itself: which link carries the cables, that it is
 * experimental, and the setting that turns it off. */
static void apple_auto_say(const struct tblink_apple_cable *a, const struct rdmany_maclink_pick *pick, int np)
{
	static int said;
	char names[160] = "";
	size_t len = 0;

	if (__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
		return;
	for (int i = 0; i < np && len + 1 < sizeof(names); i++) {
		int n = pick[i].walk < 0 ? 0 : snprintf(names + len, sizeof(names) - len, "%s%s", len ? ", " : "", a[pick[i].walk].bsd);

		if (n > 0 && (size_t)n < sizeof(names) - len)
			len += (size_t)n;
	}
	fprintf(stderr, "rdmany: no kernel extension of rdma-anywhere is loaded on this Mac: the Thunderbolt cable%s on %s %s "
		"carried by Apple's own RDMA (experimental: run on one Mac cabled to itself, not yet between two Macs; the "
		"far Mac must use it too). RDMANY_MAC_LINK=kext turns this off.\n", np > 1 ? "s" : "", names, np > 1 ? "are" : "is");
}

#else /* !RDMANY_APPLE_LINK: the release's plain build */

/* This build has one link on a Mac, our extension's: RDMANY_MAC_LINK=auto and =apple are refused with one line (no
 * device is offered under them), anything else that is not kext is said to name no link; nothing of Apple's is
 * opened or looked at, whatever the setting (rdmany_maclink.h, rdmany_maclink_plain: the rule and the lines). */
static void mac_link_config(void)
{
	char say[RDMANY_MACLINK_SAY_MAX];

	g_mac_link = rdmany_maclink_plain(getenv("RDMANY_MAC_LINK"), say, sizeof(say));
	if (say[0])
		fprintf(stderr, "%s\n", say);
}

/* the extension before it (TBDirect), which the Mac link still serves */
#define RDMANY_BUNDLE_ID_PREV	"ai.maurienne.rdma-anywhere.tb"

/* Is a kernel extension of ours loaded on this Mac? Asked of the kernel's list of loaded extensions by bundle
 * identifier: nothing is opened, no privilege is needed. 1: yes; 0: no; -1: the list could not be read. (The same
 * question, asked the same way, as tblink_apple_kext_loaded in rdmany/engine/tblink_apple_scan.c, which this build does
 * not carry.) */
static int kext_loaded(void)
{
	CFStringRef ids[2] = { CFSTR(RTBM_BUNDLE_ID), CFSTR(RDMANY_BUNDLE_ID_PREV) };
	CFStringRef keys[1] = { CFSTR("CFBundleIdentifier") };
	CFArrayRef want = CFArrayCreate(NULL, (const void **)ids, 2, &kCFTypeArrayCallBacks);
	CFArrayRef what = CFArrayCreate(NULL, (const void **)keys, 1, &kCFTypeArrayCallBacks);
	CFDictionaryRef got = NULL;
	int rc = -1;

	if (want && what) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
		got = KextManagerCopyLoadedKextInfo(want, what);
#pragma clang diagnostic pop
	}
	if (got) {
		rc = CFDictionaryGetCount(got) > 0;
		CFRelease(got);
	}
	if (want)
		CFRelease(want);
	if (what)
		CFRelease(what);
	return rc;
}

/* Said once per process, when the extension serves no cable and none is loaded at all: why there is no device. */
static void no_kext_say(void)
{
	static int said;

	if (kext_loaded() != 0 || __atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
		return;
	fprintf(stderr, "%s\n", RDMANY_MACLINK_NO_KEXT);
}
#endif /* RDMANY_APPLE_LINK */

static void where_kext(struct rdmany_where *w, const struct rdmany_link_tb_macos_cable *c)
{
	memset(w, 0, sizeof(*w));
	w->index = c->index;
	w->end = c->end;
	w->cable_id = c->cable_id;
	w->second = c->second;
	snprintf(w->key, sizeof(w->key), "%s", c->key);
	snprintf(w->far, sizeof(w->far), "%s", c->peer);
}

/* The cable ends present now. No hardware effect: a walk of the I/O registry, or the simulation's variables; for a
 * cable that only Apple's RDMA could carry, Apple's device is opened for the time of a question (its port's state,
 * its addresses). */
static int rdmany_scan(struct rdmany_where *out, int max)
{
	struct rdmany_link_tb_macos_cable c[RDMANY_MAX_DEVS];
#ifdef RDMANY_APPLE_LINK
	struct rdmany_maclink_cable kc[RDMANY_MAX_DEVS], wc[RDMANY_MAX_DEVS];
	struct rdmany_maclink_pick pick[RDMANY_MAX_DEVS];
	struct apple_ask ask;
	int na, np, loaded, now;
#endif
	int n = 0, found;

	if (simulated()) {
		for (int i = 0; i < g_sim.nport && n < max; i++) {
			unsigned int peer, cable;

			if (sim_cable(g_sim.port[i], &peer, &cable) || peer == g_sim.port[i])
				continue;	/* a port with no cable: the simulated link would not open it */
			memset(&out[n], 0, sizeof(out[n]));
			out[n].sim = 1;
			out[n].index = (unsigned int)i;
			out[n].port = g_sim.port[i];
			out[n].peer = peer;
			out[n].cable_id = cable;
			out[n].end = g_sim.port[i] < peer ? 1 : 2;
			snprintf(out[n].key, sizeof(out[n].key), "sim:%010u|%010u", out[n].end == 1 ? g_sim.port[i] : peer,
				 out[n].end == 1 ? peer : g_sim.port[i]);
			snprintf(out[n].far, sizeof(out[n].far), "sim port %u", peer);
			n++;
		}
		return n;
	}
#ifndef RDMANY_APPLE_LINK
	/* the release's plain build: our extension's cables as its scan lists them, in its order and at its positions,
	 * and nothing else; none under a setting that asks for a link this build has not (said in mac_link_config) */
	pthread_once(&g_mac_link_once, mac_link_config);
	if (g_mac_link == RDMANY_MACLINK_REFUSED)
		return 0;
	found = rdmany_link_tb_macos_scan(c, RDMANY_MAX_DEVS);
	if (!found)
		no_kext_say();
	for (int i = 0; i < found && n < max; i++)
		where_kext(&out[n++], &c[i]);
	return n;
#else
	found = rdmany_link_tb_macos_scan(c, RDMANY_MAX_DEVS);
	pthread_once(&g_mac_link_once, mac_link_config);
	/* auto: is an extension of ours loaded on this Mac at all? One that serves a cable is; else the kernel's list
	 * of loaded extensions says (a list that cannot be read counts as none) */
	loaded = found > 0 || (g_mac_link == RDMANY_MACLINK_AUTO && tblink_apple_kext_loaded() > 0);
	now = rdmany_maclink_effective(g_mac_link, loaded, found);
	/* every cable to another host as the registry itself shows it, whoever could carry it; not looked at when
	 * only our extension's cables are wanted (kext, and auto on a Mac with an extension of ours) */
	na = now == RDMANY_MACLINK_KEXT ? 0 : tblink_apple_scan(ask.a, RDMANY_MAX_DEVS);
	for (int i = 0; i < found; i++) {
		snprintf(kc[i].key, sizeof(kc[i].key), "%s", c[i].key);
		kc[i].end = c[i].end;
		kc[i].index = c[i].index;
	}
	for (int i = 0; i < na; i++) {
		snprintf(wc[i].key, sizeof(wc[i].key), "%s", ask.a[i].key);
		wc[i].end = ask.a[i].end;
		wc[i].index = 0;
	}
	/* which link carries the cables (rdmany_maclink.h): the extension's as its scan lists them, in its order and
	 * at its positions; or, under RDMANY_MAC_LINK=apple and under auto on a Mac with no extension of ours, those
	 * Apple's RDMA can carry */
	ask.ninfo = -1;
	np = rdmany_maclink_merge(g_mac_link, loaded, kc, found, wc, na, apple_usable, &ask, pick, max < RDMANY_MAX_DEVS ? max : RDMANY_MAX_DEVS);
	if (g_mac_link == RDMANY_MACLINK_AUTO && np > 0 && pick[0].walk >= 0)
		apple_auto_say(ask.a, pick, np);
	for (int i = 0; i < np; i++) {
		const struct tblink_apple_cable *ac;

		if (pick[i].kext >= 0) {
			where_kext(&out[n++], &c[pick[i].kext]);
			continue;
		}
		ac = &ask.a[pick[i].walk];
		memset(&out[n], 0, sizeof(out[n]));
		out[n].apple = 1;
		out[n].index = pick[i].index;
		out[n].end = ac->end;
		out[n].cable_id = ac->cable_id;
		out[n].self = ac->self;
		snprintf(out[n].bsd, sizeof(out[n].bsd), "%s", ac->bsd);
		snprintf(out[n].key, sizeof(out[n].key), "%s", ac->key);
		snprintf(out[n].far, sizeof(out[n].far), "%s", ac->peer);
		n++;
	}
	return n;
#endif /* RDMANY_APPLE_LINK */
}

/* The same cable end: the same position, end and name, and the same pair of domain UUIDs (the key; the far end's
 * UUID is a part of it). */
static int where_same(const struct rdmany_where *a, const struct rdmany_where *b)
{
	return a->sim == b->sim && a->apple == b->apple && a->index == b->index && a->end == b->end && a->cable_id == b->cable_id &&
	       a->port == b->port && a->peer == b->peer && !strcmp(a->key, b->key);
}

/* The system still lists this cable end where it was (the port state rule: ACTIVE while it does). What the walk
 * says of the cable's second ring pair and of the extension is kept for the cable's open (rdmany_sys_backend). */
static int rdmany_present(struct rdmany_pos *p)
{
	struct rdmany_where w[RDMANY_MAX_DEVS];
	int n = rdmany_scan(w, RDMANY_MAX_DEVS);

	for (int i = 0; i < n; i++)
		if (where_same(&w[i], &p->w)) {
			__atomic_store_n(&p->second, w[i].second, __ATOMIC_RELAXED);
			return 1;
		}
	return 0;
}

static void pos_fill(struct rdmany_pos *p)
{
	uint8_t b[16], *g;
	uint64_t h;

	pthread_once(&g_host_once, host_init);
	h = rdmany_hash(RDMANY_FNV, g_host_uuid, sizeof(g_host_uuid));
	if (p->w.sim) {
		/* the two ends of a simulated cable are two processes of one Mac standing for two hosts */
		h = rdmany_hash(h, "sim", 3);
		h = rdmany_hash(h, &p->w.port, sizeof(p->w.port));
	}
	p->host = h ? h : 1;
	/* the node GUID: this host, this cable, this end, and the position in the top byte (as rdmany_tb) */
	memcpy(b, &p->host, 8);
	b[8] = (uint8_t)p->w.cable_id;
	b[9] = (uint8_t)p->w.end;
	b[10] = (uint8_t)p->w.sim;
	memset(b + 11, 0, 5);
	h = rdmany_hash(RDMANY_FNV, b, sizeof(b));
	p->guid = (h ? h : 1) ^ ((uint64_t)(p->w.index + 1) << 56);

	/* GID 0: this host, fe80::/64 with the host's identifier in memory order, as rdmany_tb writes it. One
	 * that the engine would take for its own form (bytes 9 and 10 "RD", peer_port_of) is changed in one bit,
	 * so that a peer never reads a port out of it. */
	g = p->gid[0];
	g[0] = 0xfe;
	g[1] = 0x80;
	memcpy(g + 8, &p->host, 8);
	if (g[9] == 0x52 && g[10] == 0x44)
		g[10] ^= 1;
	/* GID 1: ::ffff:169.254.x.y, per cable position, as rdmany_tb's before root designates an address */
	g = p->gid[1];
	h = p->host ^ ((uint64_t)(p->w.index + 1) * 0x9e3779b97f4a7c15ull);
	g[10] = 0xff;
	g[11] = 0xff;
	g[12] = 169;
	g[13] = 254;
	g[14] = (uint8_t)(h >> 8);
	g[15] = (uint8_t)((h & 0xfe) | 1);
	snprintf(p->name, sizeof(p->name), "rdmany%u", p->w.index);
#ifdef RDMANY_APPLE_LINK
	if (p->w.apple) {
		/* the link over Apple's device: the device, this end, the cable's name byte, its key (hashed: the
		 * two ends compute it alike), and how the two ends meet */
		uint64_t kh = rdmany_hash(RDMANY_FNV, p->w.key, strlen(p->w.key));

		snprintf(p->spec, sizeof(p->spec), "rdma_%s:%u:%u:%016llx:%c", p->w.bsd, p->w.end, p->w.cable_id,
			 (unsigned long long)kh, p->w.self ? 'f' : 'u');
		return;
	}
#endif
	snprintf(p->spec, sizeof(p->spec), "%u", p->w.sim ? p->w.port : p->w.index);
}

/* Another cable of the listing (all[n], this one all[me]) already has a record named `name`. g_pos_lock held. */
static int name_held(const struct rdmany_where *all, int n, int me, const char *name)
{
	for (const struct rdmany_pos *p = g_pos; p; p = p->next)
		for (int j = 0; j < n && !strcmp(p->name, name); j++)
			if (j != me && where_same(&p->w, &all[j]))
				return 1;
	return 0;
}

/* The record of cable end all[me] of a listing: the one made when it was first listed, or a new one, named `name`
 * (NULL: its position name, `why` saying why when it is not empty: said once, when the record is made). A record
 * keeps the name it was made with, so a name another cable of the listing holds from an earlier listing is not given
 * again: the position name then, with a line. NULL: no memory. */
static struct rdmany_pos *pos_get(const struct rdmany_where *all, int n, int me, const char *name, const char *why)
{
	const struct rdmany_where *w = &all[me];
	struct rdmany_pos *p;
	int held = 0, made = 0;

	pthread_mutex_lock(&g_pos_lock);
	for (p = g_pos; p && !where_same(&p->w, w); p = p->next)
		;
	if (!p && (p = calloc(1, sizeof(*p)))) {
		p->w = *w;
		pos_fill(p);
		held = name && name_held(all, n, me, name);
		if (name && !held) {
			size_t len = strnlen(name, sizeof(p->name) - 1);	/* under 64: rdmany_names_parse */

			memcpy(p->name, name, len);
			p->name[len] = '\0';
		}
		p->next = g_pos;
		g_pos = p;
		made = 1;
	}
	if (p)
		__atomic_store_n(&p->second, w->second, __ATOMIC_RELAXED);
	pthread_mutex_unlock(&g_pos_lock);
	/* the device is said to be rdma-anywhere's: Apple's RDMA library may list devices named after the same ports */
	if (held)
		fprintf(stderr, "rdmany: device %s (rdma-anywhere, cable %s): %s is another device's since an earlier "
			"listing, so the position name\n", p->name, p->spec, name);
	else if (made && !name && why && why[0])
		fprintf(stderr, "rdmany: device %s (rdma-anywhere, cable %s): %s, so the position name\n", p->name, p->spec,
			why);
	return p;
}

/* The position of one of this provider's devices: the glue's alloc_device makes a bare device, and the library
 * keeps the record it was made from. */
static struct rdmany_pos *dev_pos(struct ibv_device *dev)
{
	struct verbs_sysfs_dev *s = verbs_get_device(dev)->sysfs;

	return s ? s->provider_data : NULL;
}

/*
 * The two ends of a cable as the connection manager reads them from the device's `position` file
 * (rdmany/cm/rcm_sys_rdmacore.c: " local <UUID>" and " peer <UUID>", 36 characters each, the key "<lower>|<higher>",
 * end 1 the lower): the halves of the Mac link's key, this end's first when it is end 1 (tbk_scan orders them as
 * rcm does: hexadecimal digits sort alike in either case). A simulated cable has no domain UUIDs: each end is
 * named by its port, as a UUID's text, so that both ends compute one key and the lower port is end 1, as w->end
 * says. 0, or -1 when the key's halves are not UUIDs (the manager then leaves the device alone). RDMANY_DEVICE_NAMES
 * selects a cable by the same two.
 */
static int where_uuids(const struct rdmany_where *w, char local[40], char peer[40])
{
	const char *bar = strchr(w->key, '|');
	size_t a = bar ? (size_t)(bar - w->key) : 0;

	if (w->sim) {
		snprintf(local, 40, "00000000-0000-4000-8000-%012u", w->port);
		snprintf(peer, 40, "00000000-0000-4000-8000-%012u", w->peer);
		return 0;
	}
	if (!bar || a != 36 || strlen(bar + 1) != 36)
		return -1;
	snprintf(local, 40, "%.36s", w->end == 1 ? w->key : bar + 1);
	snprintf(peer, 40, "%.36s", w->end == 1 ? bar + 1 : w->key);
	return 0;
}

/* RDMANY_DEVICE_NAMES (rdmany_names.h), read once (unset: names after the ports); g_pos_lock guards the entries'
 * lines. */
static struct rdmany_names g_names;
static pthread_once_t g_names_once = PTHREAD_ONCE_INIT;

static void names_config(void)
{
	char line[RDMANY_NAMES_LINE];

	if (rdmany_names_parse(getenv("RDMANY_DEVICE_NAMES"), &g_names, line, sizeof(line)))
		fprintf(stderr, "rdmany: %s\n", line);
}

/* The name RDMANY_DEVICE_NAMES gives each of the n cables listed (name[i] empty: the default). */
static void names_pick(const struct rdmany_where *w, int n, char name[][RDMANY_NAMES_LEN], char why[][160])
{
	char dflt[RDMANY_MAX_DEVS][24], own[RDMANY_MAX_DEVS][40], far[RDMANY_MAX_DEVS][40], line[RDMANY_NAMES_LINE];
	const char *d[RDMANY_MAX_DEVS], *o[RDMANY_MAX_DEVS], *f[RDMANY_MAX_DEVS];
	int k[RDMANY_MAX_DEVS];

	pthread_once(&g_names_once, names_config);
	for (int i = 0; i < n; i++) {
		name[i][0] = '\0';
		why[i][0] = '\0';
		snprintf(dflt[i], sizeof(dflt[i]), "rdmany%u", w[i].index);
		d[i] = dflt[i];
		o[i] = f[i] = NULL;
		if (!where_uuids(&w[i], own[i], far[i])) {
			o[i] = own[i];
			f[i] = far[i];
		}
	}
	if (!g_names.n && !g_names.iface)
		return;
	pthread_mutex_lock(&g_pos_lock);
	rdmany_names_pick(&g_names, n, d, o, f, k, line, sizeof(line));
	for (int i = 0; i < n; i++)
		if (k[i] >= 0)
			snprintf(name[i], RDMANY_NAMES_LEN, "%s", g_names.e[k[i]].name);
	pthread_mutex_unlock(&g_pos_lock);
	if (line[0])
		fprintf(stderr, "rdmany: %s\n", line);
	/* the default (unless position): rdma_<enX> for a real cable no entry named, unless a device of this listing has
	 * it; where the registry does not say, the position name and why (said once, when the record is made) */
	for (int i = 0; g_names.iface && i < n; i++) {
		char bsd[24];
		int taken = 0;

		if (name[i][0] || w[i].sim)
			continue;
		if (!o[i]) {
			snprintf(why[i], sizeof(why[i]), "no domain UUID in the cable's key, so no port to name it after");
			continue;
		}
		if (rdmany_port_interface(o[i], bsd, sizeof(bsd))) {
			snprintf(why[i], sizeof(why[i]), "no network interface below its host router (domain %.36s) in the I/O "
				 "Registry", o[i]);
			continue;
		}
		for (int j = 0; j < n; j++)
			taken |= j != i && !strncmp(name[j], "rdma_", 5) && !strcmp(name[j] + 5, bsd);
		if (taken) {
			snprintf(why[i], sizeof(why[i]), "rdma_%.20s, its port's name, is another device's", bsd);
			continue;
		}
		snprintf(name[i], RDMANY_NAMES_LEN, "rdma_%s", bsd);
	}
}

/* ---- what the library reads before any link is open: infiniband/darwin.h ---------------------------- */

static void desig_look(const char *const *listed, int n);

static int rdmany_enumerate(void (*found)(void *arg, const struct verbs_darwin_dev *dev), void *arg)
{
	struct rdmany_where w[RDMANY_MAX_DEVS];
	char name[RDMANY_MAX_DEVS][RDMANY_NAMES_LEN], why[RDMANY_MAX_DEVS][160];
	const char *listed[RDMANY_MAX_DEVS];
	struct verbs_darwin_dev d;
	int n = rdmany_scan(w, RDMANY_MAX_DEVS);

	names_pick(w, n, name, why);
	for (int i = 0; i < n; i++) {
		struct rdmany_pos *p = pos_get(w, n, i, name[i][0] ? name[i] : NULL, why[i]);

		if (!p)
			return ENOMEM;
		listed[i] = p->name;	/* a record's name stays while the process lives */
		memset(&d, 0, sizeof(d));
		snprintf(d.name, sizeof(d.name), "%s", p->name);
		snprintf(d.modalias, sizeof(d.modalias), "%s", p->w.sim ? "rdmany:sim" : "rdmany:tb");
		d.driver_id = RDMA_DRIVER_UNKNOWN;
		d.abi_ver = RDMANY_SYS_ABI_MAX;
		d.node_type = IBV_NODE_UNSPECIFIED;	/* rdmany_tb's RDMA_NODE_UNSPECIFIED: transport unspecified */
		d.node_guid = p->guid;
		d.num_ports = 1;
		/* the glue's helper thread raises completion events (see the head of this file): the library makes
		 * completion channels for these devices */
		d.caps = VERBS_DARWIN_CAP_EVENTS;
		d.provider_data = p;
		found(arg, &d);
	}
	desig_look(listed, n);
	return 0;
}

/* The designated addresses (see the head of this file), taken from the environment once (rdmany_names.h,
 * rdmany_desig_read). */
_Static_assert(RDMANY_NAMES_LEN == IBV_SYSFS_NAME_MAX, "an entry's device name holds any device's");
static struct rdmany_desig g_desig;
static pthread_once_t g_desig_once = PTHREAD_ONCE_INIT;
static int g_desig_looked;	/* the first listing looked at the devices the entries name */

static void desig_config(void)
{
	char line[RDMANY_NAMES_LINE];

	rdmany_desig_read(&g_desig, line, sizeof(line));
	if (line[0])
		fprintf(stderr, "rdmany: %s\n", line);
}

/* At the first listing of the process, one line for each entry of RDMANY_DESIGNATED that names a device this process
 * does not list (rdmany_desig_unlisted): it designates nothing. Said whatever RDMANY_QUIET (the switch for advisory
 * lines) says: a setting the user wrote had no effect. Later listings say nothing more. */
static void desig_look(const char *const *listed, int n)
{
	char line[RDMANY_MAX_DEVS * RDMANY_NAMES_LEN + 512];

	if (__atomic_exchange_n(&g_desig_looked, 1, __ATOMIC_ACQ_REL))
		return;
	pthread_once(&g_desig_once, desig_config);
	for (int k = 0; k < g_desig.n; k++)
		if (rdmany_desig_unlisted(&g_desig, k, listed, n, line, sizeof(line)))
			fprintf(stderr, "rdmany: %s\n", line);
}

/* GID entry i of a cable position: a designated address where one was given for it, else the position's own. */
static void pos_gid(const struct rdmany_pos *p, unsigned int i, uint8_t out[16])
{
	unsigned int k = 0;

	pthread_once(&g_desig_once, desig_config);
	memcpy(out, p->gid[i], 16);
	for (int j = 0; i && j < g_desig.n; j++) {
		if (g_desig.e[j].dev[0] && strcmp(g_desig.e[j].dev, p->name))
			continue;
		if (++k == i) {
			memset(out, 0, 16);
			out[10] = 0xff;
			out[11] = 0xff;
			memcpy(out + 12, g_desig.e[j].addr, 4);
			return;
		}
	}
}

static int gid_text(const uint8_t *g, char *buf, size_t size)
{
	return snprintf(buf, size, "%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x",
			g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], g[8], g[9], g[10], g[11], g[12], g[13], g[14],
			g[15]);
}

/* The two ends of a position's cable, as its `position` file gives them (where_uuids). */
static int pos_uuids(const struct rdmany_pos *p, char local[40], char peer[40])
{
	return where_uuids(&p->w, local, peer);
}

/* The files of a device that the library reads, as the kernel writes them for rdmany_tb's devices. The files
 * rdmany_tb has not (hca_type, hw_rev, a network device per GID) are absent here as there; board_id names the link
 * that carries the device, and `link` says it in words with whose choice it was. `position` is
 * rdmany_tb's attribute in the words the connection manager reads (pos_uuids), after the link's name for the cable
 * (no walk of the registry for it: that is the port's state). */
static ssize_t rdmany_read_attr(void *provider_data, const char *path, char *buf, size_t size)
{
	const struct rdmany_pos *p = provider_data;
	char local[40], peer[40];
	unsigned int port, i;
	uint8_t gid[16];
	char tail;
	int n;

	if (!p || !size) {
		errno = EINVAL;
		return -1;
	}
	if (sscanf(path, "ports/%u/gids/%u%c", &port, &i, &tail) == 2 && port == 1 && i < RDMANY_GIDS) {
		pos_gid(p, i, gid);
		n = gid_text(gid, buf, size);
	} else if (sscanf(path, "ports/%u/gid_attrs/types/%u%c", &port, &i, &tail) == 2 && port == 1 && i < RDMANY_GIDS)
		n = snprintf(buf, size, "IB/RoCE v1");
	else if (!strcmp(path, "ports/1/pkeys/0"))
		n = snprintf(buf, size, "0xffff");
	else if (!strcmp(path, "node_guid"))
		n = snprintf(buf, size, "%04x:%04x:%04x:%04x", (unsigned int)(p->guid >> 48) & 0xffff,
			     (unsigned int)(p->guid >> 32) & 0xffff, (unsigned int)(p->guid >> 16) & 0xffff,
			     (unsigned int)p->guid & 0xffff);
	else if (!strcmp(path, "node_type"))
		n = snprintf(buf, size, "%d: unspecified", (int)IBV_NODE_UNSPECIFIED);
	else if (!strcmp(path, "fw_ver"))
		n = snprintf(buf, size, "%s", RDMANY_FW_VER);
	else if (!strcmp(path, "device/modalias"))
		n = snprintf(buf, size, "%s", p->w.sim ? "rdmany:sim" : "rdmany:tb");
	else if (!strcmp(path, "position") && !pos_uuids(p, local, peer))
		n = snprintf(buf, size, "%s local %s peer %s", p->spec, local, peer);
	else if (!strcmp(path, "board_id"))
		/* which link carries the device, one fixed word per kind of link, as the stock ibv_devinfo prints it:
		 * "rings" (a kernel piece of ours drives the cable's rings: the Mac extension here, the module on
		 * Linux), "apple-rdma" (Apple's own RDMA over Thunderbolt carries our frames), "sim" */
#ifdef RDMANY_APPLE_LINK
		n = snprintf(buf, size, "%s", p->w.sim ? "sim" : p->w.apple ? "apple-rdma" : "rings");
#else
		n = snprintf(buf, size, "%s", p->w.sim ? "sim" : "rings");
#endif
	else if (!strcmp(path, "link"))
		/* which link carries the cable, and by whose choice (RDMANY_MAC_LINK) */
#ifdef RDMANY_APPLE_LINK
		n = p->w.sim ? snprintf(buf, size, "simulated") :
		    p->w.apple ? snprintf(buf, size, "apple: Apple's RDMA over Thunderbolt, device rdma_%s, experimental (%s)", p->w.bsd,
					  g_mac_link == RDMANY_MACLINK_APPLE ? "RDMANY_MAC_LINK=apple" :
					  "auto: no kernel extension of ours is loaded on this Mac") :
		    snprintf(buf, size, "kext: our kernel extension's rings (%s)",
			     g_mac_link == RDMANY_MACLINK_KEXT ? "RDMANY_MAC_LINK=kext" :
			     "auto: a kernel extension of ours is loaded on this Mac");
#else
		n = p->w.sim ? snprintf(buf, size, "simulated") :
		    snprintf(buf, size, "kext: our kernel extension's rings (the only link of this build)");
#endif
	else {
		errno = ENOENT;
		return -1;
	}
	if (n < 0 || (size_t)n >= size) {
		errno = EOVERFLOW;
		return -1;
	}
	return n;
}

/*
 * fork() needs no advice from the library with this provider (darwin.h, fork_unneeded), unless zero copy was asked.
 * Every mapping the kernel extension makes in a process (rings, buffers, register pages, status page) is made not
 * to be inherited, so a forked child has none of them; and in the default data path the engine copies between the
 * caller's memory and the extension's buffers from the process, so no page of the caller's is given to the
 * controller and a copy-on-write split after a fork changes nothing the hardware sees. With zero copy
 * (RDMANY_LINK_ZC) the extension wires caller memory for the controller, and what a fork does to a wired page is not
 * established: the answer is then no. Bit 4 alone wires nothing, but any bit counts, which is simpler and wrong only
 * on the side of caution.
 *
 * The variable is parsed exactly as the engine parses it when it opens a link (backend_link.c: base 0, the three bits
 * it knows), so that the answer is no exactly when the engine will turn zero copy on ("0", "0x0" and "8" leave it off
 * in both). It is read at each question, as the engine reads it at each link: a process that changes it after asking
 * has the answer of the moment it asked.
 *
 * The simulated cable's files, unlike the extension's mappings, are shared with a child: they are no device's
 * memory, and a shared mapping is not split at a fork, so the parent's stores keep reaching them.
 */
static int rdmany_fork_unneeded(void)
{
	const char *v = getenv("RDMANY_LINK_ZC");

	return !(v && *v && (strtoul(v, NULL, 0) & 7));
}

/*
 * The layer's reader has taken a record off a channel and asks, before the library follows its pointer
 * (darwin.h, comp_event_alive): the glue's table of live queues answers by the pointer's value and, if the
 * queue is alive, counts the event read in the same step (rdmany_cq_event_read). Called under the layer's
 * lock: g_obj_lock, which is held while that lock is taken, is not taken here.
 */
static int rdmany_comp_event_alive(struct ibv_cq *cq)
{
	return rdmany_cq_event_read(cq);
}

/*
 * The asynchronous events of queue pairs and shared receive queues, counted as a kernel counts them: what this file
 * put on a context's asynchronous descriptor (rdmany_sys_qp_event, rdmany_sys_srq_event) and what the application
 * read of it (the layer's reader asks rdmany_async_event_alive before the library follows the record's pointer). A
 * destruction drops the object's records not yet read (verbs_darwin_async_close) and waits until those read have been
 * acknowledged, as ibv_cmd_destroy_qp() and ibv_cmd_destroy_srq() wait on the kernel's count: ibv_ack_async_event()
 * counts them in the object's events_completed. One entry per live object, by its address, compared and never
 * followed. g_aev_lock is a leaf: taken under the layer's lock (the reader, the close) and under g_obj_lock (a put),
 * and nothing is taken under it.
 */
struct rdmany_aev {
	uintptr_t obj;			/* the struct ibv_qp or ibv_srq */
	unsigned int written, read;
};

static pthread_mutex_t g_aev_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rdmany_aev *g_aev;
static unsigned int g_naev, g_aev_cap;
static unsigned int g_aev_closed_read;	/* what the last aev_closed found read; g_obj_lock's, as in rdmany_sys_destroy_* */

/* g_aev_lock held. */
static struct rdmany_aev *aev_find(uintptr_t obj)
{
	for (unsigned int i = 0; i < g_naev; i++)
		if (g_aev[i].obj == obj)
			return &g_aev[i];
	return NULL;
}

/* An object made: its count starts. An entry left by an object of the same address that was never destroyed (its
 * context closed with it) is taken over: that object is gone. 0 or ENOMEM. */
static int aev_add(const void *obj)
{
	struct rdmany_aev *a;
	int ret = 0;

	pthread_mutex_lock(&g_aev_lock);
	a = aev_find((uintptr_t)obj);
	if (!a && g_naev == g_aev_cap) {
		unsigned int cap = g_aev_cap ? 2 * g_aev_cap : 64;
		struct rdmany_aev *t = realloc(g_aev, cap * sizeof(*t));

		if (t) {
			g_aev = t;
			g_aev_cap = cap;
		}
	}
	if (!a && g_naev < g_aev_cap)
		a = &g_aev[g_naev++];
	if (a) {
		a->obj = (uintptr_t)obj;
		a->written = a->read = 0;
	} else {
		ret = ENOMEM;
	}
	pthread_mutex_unlock(&g_aev_lock);
	return ret;
}

/* One more record of obj's on its context's descriptor. */
static void aev_written(const void *obj)
{
	struct rdmany_aev *a;

	pthread_mutex_lock(&g_aev_lock);
	if ((a = aev_find((uintptr_t)obj)))
		a->written++;
	pthread_mutex_unlock(&g_aev_lock);
}

/* An object that failed to be made, or whose count was taken by aev_closed: its entry goes. */
static void aev_forget(const void *obj)
{
	struct rdmany_aev *a;

	pthread_mutex_lock(&g_aev_lock);
	if ((a = aev_find((uintptr_t)obj)))
		*a = g_aev[--g_naev];
	pthread_mutex_unlock(&g_aev_lock);
}

/* The layer's reader asks, under its lock (darwin.h, async_event_alive): a record naming a live object is counted as
 * read and handed out; one naming an object no longer here is dropped. */
static int rdmany_async_event_alive(uint64_t element, uint32_t event_type)
{
	struct rdmany_aev *a;
	int alive;

	(void)event_type;
	pthread_mutex_lock(&g_aev_lock);
	a = aev_find((uintptr_t)element);
	alive = a != NULL;
	if (alive)
		a->read++;
	pthread_mutex_unlock(&g_aev_lock);
	return alive;
}

/* The layer's closed() of verbs_darwin_async_close, under its lock, with g_obj_lock held by the destruction: the
 * entry goes (the reader drops what still names the object from now on), its count of events read is kept for the
 * wait, and the number written and not read is returned. */
static unsigned int aev_closed(uint64_t element)
{
	struct rdmany_aev *a;
	unsigned int unread = 0;

	pthread_mutex_lock(&g_aev_lock);
	g_aev_closed_read = 0;
	if ((a = aev_find((uintptr_t)element))) {
		g_aev_closed_read = a->read;
		unread = a->written - a->read;
		*a = g_aev[--g_naev];
	}
	pthread_mutex_unlock(&g_aev_lock);
	return unread;
}

static const struct verbs_darwin_ops rdmany_darwin_ops = {
	.enumerate = rdmany_enumerate,
	.read_attr = rdmany_read_attr,
	.fork_unneeded = rdmany_fork_unneeded,
	.comp_event_alive = rdmany_comp_event_alive,
	.async_event_alive = rdmany_async_event_alive,
};

/* The library lists the devices before it loads any provider: this one is linked in and says so at load. */
static void __attribute__((constructor)) rdmany_darwin_init(void)
{
	verbs_darwin_register(&rdmany_darwin_ops);
}

/* ---- the device and the context ------------------------------------------------------------- */

const struct verbs_match_ent rdmany_sys_match_table[] = {
	VERBS_MODALIAS_MATCH("rdmany:*", NULL),
	{}
};

struct rdmany_sys_ctx {
	struct rdmany_pos *pos;
};

int rdmany_sys_context_init(struct verbs_context *vctx, struct rdmany_sys_ctx **out, unsigned int *port,
			    unsigned int *peer_port)
{
	struct rdmany_pos *pos = dev_pos(vctx->context.device);
	struct rdmany_sys_ctx *sys;

	if (!pos)
		return ENODEV;
	sys = calloc(1, sizeof(*sys));
	if (!sys)
		return ENOMEM;
	sys->pos = pos;
	/* the first real device a process opens: one look at macOS's Thunderbolt Bridge, and one line if it can or
	 * does circulate frames between this Mac's ports (rdmany_bridge.h; RDMANY_BRIDGE_CHECK=0 skips it) */
	if (!pos->w.sim)
		rdmany_bridge_check_once();
	/* what ibv_cmd_get_context() fills on Linux (rdmany_tb's device has one vector); the descriptor the library
	 * handed in is the Darwin layer's, and the asynchronous one the library makes itself after this returns */
	vctx->context.num_comp_vectors = 1;
	/* Both ends as the engine's link names them: a cable's ends are 1 and 2 (the lower domain UUID is 1); the
	 * simulated link names each end by its port, the two that RDMANY_SIM_GROUP pairs (link_sim.c). Without
	 * routing the glue tells the engine its peer as the other one, plus one. */
	if (pos->w.sim) {
		*port = pos->w.port;
		*peer_port = pos->w.peer;
	} else {
		*port = pos->w.end;
		*peer_port = 3 - pos->w.end;
	}
	*out = sys;
	return 0;
}

void rdmany_sys_context_fini(struct rdmany_sys_ctx *sys)
{
	free(sys);
}

int rdmany_sys_query_device_ex(struct ibv_context *context, const struct ibv_query_device_ex_input *input,
			       struct ibv_device_attr_ex *attr, size_t attr_size)
{
	struct rdmany_sys_ctx *sys = rdmany_context_sys(context);
	struct ibv_device_attr *a = &attr->orig_attr;

	/* the checks and the clearing of ibv_cmd_query_device_any(); ibv_query_device() passes orig_attr's size */
	if (input && input->comp_mask)
		return EINVAL;
	if (attr_size < sizeof(*a))
		return EINVAL;
	if (!sys)
		return ENODEV;
	memset(attr, 0, attr_size);
	/* as rdmany_tb's query_device answers; the glue writes fw_ver after this */
	a->node_guid = htobe64(sys->pos->guid);
	a->sys_image_guid = htobe64(sys->pos->host);
	a->max_mr_size = RDMANY_REG_MAX;
	a->page_size_cap = (uint64_t)sysconf(_SC_PAGESIZE);
	a->hw_ver = RDMANY_SYS_ABI_MAX;
	a->max_qp = RDMANY_MAX_QP;
	a->max_qp_wr = RDMANY_MAX_WR;
	a->max_sge = RDMANY_MAX_SGE;
	a->max_sge_rd = 0;
	a->max_cq = RDMANY_MAX_CQ;
	a->max_cqe = RDMANY_MAX_CQE;
	a->max_mr = RDMANY_MAX_MR;
	a->max_pd = RDMANY_MAX_PD;
	a->max_ah = RDMANY_MAX_AH;
	/* shared receive queues, as rdmany_tb answers (the glue reports none where it offers none); no resize */
	a->max_srq = RDMANY_MAX_SRQ;
	a->max_srq_wr = RDMANY_MAX_WR;
	a->max_srq_sge = RDMANY_MAX_SGE;
	a->atomic_cap = IBV_ATOMIC_NONE;
	a->max_pkeys = 1;
	a->phys_port_cnt = 1;
	if (attr_size >= offsetof(struct ibv_device_attr_ex, phys_port_cnt_ex) + sizeof(attr->phys_port_cnt_ex))
		attr->phys_port_cnt_ex = 1;
	return 0;
}

/* Every region of this seam has a key of the engine's random format (key_get): one-sided operations may be offered. */
int rdmany_sys_keys_random(struct ibv_context *context)
{
	(void)context;
	return 1;
}

int rdmany_sys_query_port(struct ibv_context *context, uint8_t port, struct ibv_port_attr *attr)
{
	struct rdmany_sys_ctx *sys = rdmany_context_sys(context);
	int present;

	if (!sys)
		return ENODEV;
	if (port != 1)
		return EINVAL;
	/* ACTIVE means: the system lists a host at the other end of this cable, now (a fresh walk of the
	 * registry). Not that the link was opened or heard anything. */
	present = rdmany_present(sys->pos);
	memset(attr, 0, sizeof(*attr));		/* the library always hands a whole structure */
	attr->state = present ? IBV_PORT_ACTIVE : IBV_PORT_DOWN;
	attr->phys_state = present ? RDMANY_PHYS_LINK_UP : RDMANY_PHYS_DISABLED;
	attr->max_mtu = IBV_MTU_4096;
	attr->active_mtu = IBV_MTU_4096;
	attr->gid_tbl_len = RDMANY_GIDS;
	attr->pkey_tbl_len = 1;
	/* which end of the cable this is, plus one: what the engine calls its port, and where an engine at the
	 * other end that was given only a LID finds its peer (the glue puts the node there with routing) */
	attr->lid = (uint16_t)(sys->pos->w.end + 1);
	attr->max_msg_sz = RDMANY_MAX_MSG;
	attr->max_vl_num = 1;
	/* the walk of the registry does not read the link's speed, so a fixed figure is reported: 4X at QDR, 40 Gb/s,
	 * what rdmany_tb reports on Linux for a 40 Gb/s link, so that both systems answer alike */
	attr->active_width = RDMANY_WIDTH_4X;
	attr->active_speed = RDMANY_SPEED_QDR;
	attr->active_speed_ex = RDMANY_SPEED_QDR;
	/* no protocol of InfiniBand's is spoken: the kernel reports Ethernet for such a port, and so do we */
	attr->link_layer = IBV_LINK_LAYER_ETHERNET;
	return 0;
}

/* ---- objects: records in the process ------------------------------------------------------------ */

enum { RDMANY_OBJ_PD = 1, RDMANY_OBJ_CQ, RDMANY_OBJ_MR, RDMANY_OBJ_QP, RDMANY_OBJ_AH, RDMANY_OBJ_SRQ };

/*
 * The record of an object, found again by the public structure's handle, which is the record's place in
 * g_obj (a free place is taken again, as a kernel's handles are).
 */
struct rdmany_obj {
	int kind;
	const void *pub;		/* the public structure it is the record of */
	unsigned int uses;		/* a domain: its regions, queue pairs, address handles and shared receive queues;
					 * a queue or a shared receive queue: the queue pairs on it */
	uint32_t key;			/* a region's keys */
	uint32_t pd, scq, rcq;		/* the records a region, an address handle or a shared receive queue (pd) or a
					 * queue pair (all three) holds a use of */
	uint32_t srq;			/* a queue pair's shared receive queue, 0: none (a use of it held) */
	/* a queue pair's */
	enum ibv_qp_state state;	/* as checked here; the library keeps its own copy in ibv_qp */
	enum ibv_qp_type type;
	int sq_sig_all;
	struct ibv_qp_cap cap;
	struct ibv_qp_attr attr;	/* what was set, for query */
	int err_said, lastwqe_said;	/* raised for this entry into the error state: an affiliated error, and
					 * LAST_WQE_REACHED (rdmany_sys_qp_event) */
	/* a shared receive queue's */
	unsigned int max_wr, max_sge;
	unsigned int limit;		/* armed; 0: not armed (and once it fired) */
	struct rdmany_pos *pos;		/* the device whose count (of queue pairs, regions or address handles) this one
					 * holds */
};

/*
 * The records' lock. The order of the locks a call into this file may meet, outermost first:
 *
 *   1. the glue's: a context's lock, then g_ev_lock (its order, provider.c). The glue holds them when it calls
 *      rdmany_sys_cq_event (g_ev_lock, and a context's lock too when the application's own ibv_modify_qp or
 *      ibv_post_recv raises the event) and rdmany_sys_modify_qp (a context's lock, from rdmany_mirror_error;
 *      both, when the engine refuses a ready-to-receive);
 *   2. g_obj_lock, taken by every rdmany_sys_* object call, and held across the Darwin layer's calls in
 *      rdmany_sys_cq_event and rdmany_sys_destroy_cq;
 *   3. the Darwin layer's lock (cmd.c, fd_lock), which the layer's reader holds while it asks
 *      rdmany_comp_event_alive;
 *   4. the glue's g_evc_lock, under which nothing is taken (rdmany_cq_event_read, rdmany_cq_event_close), and this
 *      file's g_aev_lock, under which nothing is taken either (the asynchronous events' counts: struct rdmany_aev;
 *      taken under the layer's lock by rdmany_async_event_alive and aev_closed, and under g_obj_lock by a put).
 *
 * Hence: nothing called under the layer's lock (rdmany_comp_event_alive, rdmany_comp_closed) takes g_obj_lock,
 * and nothing of this file calls into the glue with g_obj_lock held but those two leaf calls. No path takes
 * g_obj_lock twice: none of this file's functions that hold it calls the glue's raise, and the glue raises
 * (rdmany_raise) only from its helper thread, from the application's ibv_modify_qp once rdmany_sys_modify_qp
 * has let g_obj_lock go, and from ibv_post_recv, which calls nothing of this file before.
 */
static pthread_mutex_t g_obj_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rdmany_obj **g_obj;	/* by handle; place 0 is never used */
static uint32_t g_obj_cap, g_obj_next = 1;
static uint64_t g_keys[RDMANY_KEYS / 64];	/* region key indexes in use, in the whole process */
static uint32_t g_key_tags[RDMANY_KEYS];	/* the tag each index was given last */

/* A record and its handle. g_obj_lock held. NULL: no memory, or too many objects. */
static struct rdmany_obj *obj_new(int kind, const void *pub, uint32_t *handle)
{
	struct rdmany_obj *o = calloc(1, sizeof(*o));
	uint32_t h = 0;

	if (!o)
		return NULL;
	for (uint32_t i = 1; i < g_obj_cap && !h; i++) {
		uint32_t k = 1 + (g_obj_next - 1 + i - 1) % (g_obj_cap - 1);

		if (!g_obj[k])
			h = k;
	}
	if (!h) {
		uint32_t cap = g_obj_cap ? 2 * g_obj_cap : 256;
		struct rdmany_obj **t = cap <= RDMANY_MAX_OBJS ? realloc(g_obj, cap * sizeof(*t)) : NULL;

		if (!t) {
			free(o);
			return NULL;
		}
		memset(t + g_obj_cap, 0, (cap - g_obj_cap) * sizeof(*t));
		h = g_obj_cap ? g_obj_cap : 1;
		g_obj = t;
		g_obj_cap = cap;
	}
	o->kind = kind;
	o->pub = pub;
	g_obj[h] = o;
	g_obj_next = h + 1 < g_obj_cap ? h + 1 : 1;
	*handle = h;
	return o;
}

/* The record of handle h, if it is one of that kind (and of that public structure, when given). Lock held. */
static struct rdmany_obj *obj_at(uint32_t h, int kind, const void *pub)
{
	struct rdmany_obj *o = h < g_obj_cap ? g_obj[h] : NULL;

	return o && o->kind == kind && (!pub || o->pub == pub) ? o : NULL;
}

static void obj_free(uint32_t h)
{
	free(g_obj[h]);
	g_obj[h] = NULL;
}

static void use_drop(uint32_t h, int kind)
{
	struct rdmany_obj *o = obj_at(h, kind, NULL);

	if (o && o->uses)
		o->uses--;
}

/* A region's key in the engine's format (rdmany/glue.h, RDMANY_VERBS_KEY_SHIFT; rdmany_sys.h), as rdmany_tb makes it for a
 * provider that asks: index << RDMANY_VERBS_KEY_SHIFT | tag. The index is the first free one from a random start, from 1
 * (index 0 never: the engine refuses it), unique in the process, so on every device, and within the engine's
 * table; the tag is RDMANY_VERBS_KEY_SHIFT random bits drawn anew at each registration, never the index's previous one,
 * so that a peer cannot guess a key, nor reach a region by a key it saw before. Lock held. 0: none left. */
static uint32_t key_get(void)
{
	uint32_t start = arc4random_uniform(RDMANY_KEYS - 1), tag;

	for (uint32_t i = 0; i < RDMANY_KEYS - 1; i++) {
		uint32_t k = 1 + (start + i) % (RDMANY_KEYS - 1);

		if (g_keys[k / 64] & (1ull << (k % 64)))
			continue;
		do
			tag = arc4random() & RDMANY_VERBS_KEY_TAG_MASK;
		while (tag == g_key_tags[k]);
		g_keys[k / 64] |= 1ull << (k % 64);
		g_key_tags[k] = tag;
		return k << RDMANY_VERBS_KEY_SHIFT | tag;
	}
	return 0;
}

static void key_put(uint32_t key)
{
	uint32_t k = key >> RDMANY_VERBS_KEY_SHIFT;

	if (k && k < RDMANY_KEYS)
		g_keys[k / 64] &= ~(1ull << (k % 64));
}

int rdmany_sys_alloc_pd(struct ibv_context *context, struct ibv_pd *pd)
{
	uint32_t h;
	int ok;

	pthread_mutex_lock(&g_obj_lock);
	ok = obj_new(RDMANY_OBJ_PD, pd, &h) != NULL;
	pthread_mutex_unlock(&g_obj_lock);
	if (!ok)
		return ENOMEM;
	/* what ibv_cmd_alloc_pd() fills */
	pd->handle = h;
	pd->context = context;
	return 0;
}

int rdmany_sys_dealloc_pd(struct ibv_pd *pd)
{
	struct rdmany_obj *o;
	int ret = 0;

	pthread_mutex_lock(&g_obj_lock);
	o = obj_at(pd->handle, RDMANY_OBJ_PD, pd);
	if (!o)
		ret = EINVAL;
	else if (o->uses)
		ret = EBUSY;	/* regions or queue pairs are still on it: the kernel's core says the same */
	else
		obj_free(pd->handle);
	pthread_mutex_unlock(&g_obj_lock);
	return ret;
}

int rdmany_sys_reg_mr(struct ibv_pd *pd, void *addr, size_t length, uint64_t hca_va, int access,
		      struct verbs_mr *vmr)
{
	struct rdmany_pos *pos = dev_pos(pd->context->device);
	struct rdmany_obj *p, *o = NULL;
	uint32_t h = 0, key = 0;
	int ret = 0;

	/* as rdmany_tb, the iova is the engine's (its work requests carry process addresses); a region whose end wraps
	 * past the address space's, by its address or by its iova, is refused as the kernel's core refuses it in its
	 * pinning (ib_umem_get) and the engine refuses it in its own registration: no bound checked against it would
	 * hold */
	if ((uintptr_t)addr + length < (uintptr_t)addr || hca_va + length < hca_va)
		return EINVAL;
	/* the kernel's core, before the driver sees the region (ib_check_mr_access, called by ib_uverbs_reg_mr): a
	 * region that a peer may write, or work atomics on, must be writable locally as well */
	if ((access & (IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_ATOMIC)) && !(access & IBV_ACCESS_LOCAL_WRITE))
		return EINVAL;
	/* rdmany_tb's checks; nothing is pinned here (see the head of this file) */
	if (!length || length > RDMANY_REG_MAX)
		return EINVAL;
	if (access & IBV_ACCESS_ON_DEMAND)
		return EOPNOTSUPP;
	pthread_mutex_lock(&g_obj_lock);
	p = obj_at(pd->handle, RDMANY_OBJ_PD, pd);
	if (!p)
		ret = EINVAL;
	else if (pos && pos->nmrs >= RDMANY_MAX_MR)
		ret = ENOMEM;	/* the device holds max_mr regions, as query_device says (rdmany_tb refuses the next too) */
	else if (!(key = key_get()))
		ret = ENOMEM;	/* what the engine says of a key beyond its table */
	else if (!(o = obj_new(RDMANY_OBJ_MR, vmr, &h))) {
		key_put(key);
		ret = ENOMEM;
	} else {
		o->key = key;
		o->pd = pd->handle;
		o->pos = pos;
		if (pos)
			pos->nmrs++;
		p->uses++;
	}
	pthread_mutex_unlock(&g_obj_lock);
	if (ret)
		return ret;
	/* what ibv_cmd_reg_mr() fills; ibv_reg_mr() sets context, pd, addr and length again when this returns */
	vmr->ibv_mr.handle = h;
	vmr->ibv_mr.lkey = key;
	vmr->ibv_mr.rkey = key;
	vmr->ibv_mr.context = pd->context;
	vmr->mr_type = IBV_MR_TYPE_MR;
	vmr->access = access;
	return 0;
}

int rdmany_sys_dereg_mr(struct verbs_mr *vmr)
{
	struct rdmany_obj *o;
	int ret = 0;

	pthread_mutex_lock(&g_obj_lock);
	o = obj_at(vmr->ibv_mr.handle, RDMANY_OBJ_MR, vmr);
	if (!o) {
		ret = EINVAL;
	} else {
		key_put(o->key);
		if (o->pos)
			o->pos->nmrs--;
		use_drop(o->pd, RDMANY_OBJ_PD);
		obj_free(vmr->ibv_mr.handle);
	}
	pthread_mutex_unlock(&g_obj_lock);
	return ret;
}

int rdmany_sys_create_cq(struct ibv_context *context, int cqe, struct ibv_comp_channel *channel, int comp_vector,
			 struct ibv_cq *cq)
{
	uint32_t h;
	int ok;

	/* The kernel's core finds the channel among the caller's own descriptors: another context's is EBADF
	 * (lookup_get_fd_uobject in drivers/infiniband/core/rdma_core.c). Every channel of this context is the
	 * Darwin layer's: the library makes one only for a device that raises events. */
	if (channel && channel->context != context)
		return EBADF;
	/* the core's check of the vector, an unsigned number below the device's count (one, set at the context's
	 * making): EINVAL (create_cq in uverbs_cmd.c, UVERBS_METHOD_CQ_CREATE in uverbs_std_types_cq.c) */
	if ((uint32_t)comp_vector >= (uint32_t)context->num_comp_vectors)
		return EINVAL;
	/* rdmany_tb's check */
	if (cqe < 1 || cqe > RDMANY_MAX_CQE)
		return EINVAL;
	pthread_mutex_lock(&g_obj_lock);
	ok = obj_new(RDMANY_OBJ_CQ, cq, &h) != NULL;
	pthread_mutex_unlock(&g_obj_lock);
	if (!ok)
		return ENOMEM;
	/* What ibv_cmd_create_cq() fills; ibv_create_cq() then sets the channel, the user's context, the event
	 * counts and the lock (verbs_init_cq), before the application can arm the queue. Nothing of the channel is
	 * kept here: the Darwin layer reads it from cq->channel when an event is put, and the record is what
	 * rdmany_sys_cq_event looks for. */
	cq->context = context;
	cq->handle = h;
	cq->cqe = cqe;
	return 0;
}

/*
 * Put one event on the queue's channel. Called by the glue under g_ev_lock (which it also takes before it
 * destroys a queue), at most once per ibv_req_notify_cq: from a helper thread, or from the application's own
 * ibv_modify_qp or ibv_post_recv, which hold the context's lock too (g_obj_lock says the order; neither holds
 * g_obj_lock here). g_obj_lock is held across the Darwin layer's call: while the record is found,
 * rdmany_sys_destroy_cq has not returned, so the glue has not freed the queue, ibv_destroy_cq() has not let go
 * of the channel (its count of queues keeps ibv_destroy_comp_channel() from closing the descriptor), and the
 * layer writes the record to its own end of the channel's socket pair, found under its own lock by the number
 * of the application's end (cmd.c, queue_event): never to a descriptor of another owner. The layer never
 * blocks: EAGAIN when the application left too many events unread, EPIPE when it closed its end.
 */
int rdmany_sys_cq_event(struct ibv_cq *cq)
{
	int ret;

	pthread_mutex_lock(&g_obj_lock);
	ret = obj_at(cq->handle, RDMANY_OBJ_CQ, cq) ? verbs_darwin_comp_event(cq) : EINVAL;
	pthread_mutex_unlock(&g_obj_lock);
	return ret;
}

/* upstream's debug switch (VERBS_DEBUG, which the build scripts define): what only a debug build says */
#ifdef VERBS_DEBUG
#define RDMANY_DEBUG_BUILD	1
#else
#define RDMANY_DEBUG_BUILD	0
#endif

static unsigned int g_cq_unread;	/* what the last rdmany_comp_closed counted. g_obj_lock */

/* The layer's closed() of verbs_darwin_comp_close (darwin.h): the glue closes the queue in its table of live
 * queues and says how many of its events were written and not read. Under the layer's lock, with g_obj_lock
 * held by rdmany_sys_destroy_cq. */
static unsigned int rdmany_comp_closed(struct ibv_cq *cq)
{
	g_cq_unread = rdmany_cq_event_close(cq);
	return g_cq_unread;
}

/*
 * What the kernel does when a queue on a channel goes is done here with the glue's counts (rdmany_sys.h). The
 * kernel takes the queue's events not yet read off the channel (ib_uverbs_release_ucq in
 * drivers/infiniband/core/uverbs_main.c): once the destruction is sure to succeed (the record found, no queue
 * pair on the queue), the Darwin layer, under its own lock, has the glue close the queue (from then on the
 * layer's reader drops a record naming it, and its count of events read is final) and drops the queue's records
 * still on the channel, the others kept in their order, so that no record names the queue's address once the
 * glue frees it. g_obj_lock is held across: a rdmany_sys_cq_event for the queue finds no record from the moment
 * it is freed (the glue has taken the queue off its armed list before this call anyway). And ibv_cmd_destroy_cq()
 * waits until the events read have been acknowledged (libibverbs/cmd_cq.c): here the glue does, after this
 * returns (rdmany_sys_cq_waits_for_acks), on the count of events read that the layer's reader kept.
 */
int rdmany_sys_destroy_cq(struct ibv_cq *cq)
{
	struct rdmany_obj *o;
	unsigned int dropped;
	int ret = 0;

	pthread_mutex_lock(&g_obj_lock);
	o = obj_at(cq->handle, RDMANY_OBJ_CQ, cq);
	if (!o) {
		ret = EINVAL;
	} else if (o->uses) {
		ret = EBUSY;	/* queue pairs still use it */
	} else {
		obj_free(cq->handle);
		if (cq->channel) {
			g_cq_unread = 0;
			dropped = verbs_darwin_comp_close(cq, rdmany_comp_closed);
			/* every record naming the queue is dropped; a number other than the glue's count is a fault
			 * in the counts, or a channel the application closed itself */
			if (RDMANY_DEBUG_BUILD && dropped != g_cq_unread)
				fprintf(stderr, "rdmany: %s: a completion queue destroyed with %u events unread by the "
					"glue's count, and %u records of it on its channel\n",
					ibv_get_device_name(cq->context->device), g_cq_unread, dropped);
		}
	}
	pthread_mutex_unlock(&g_obj_lock);
	return ret;
}

/* 0: this file closes the queue in the glue's table itself (rdmany_sys_destroy_cq), with no count of its own to
 * wait for; the glue waits for the application's acknowledgements after rdmany_sys_destroy_cq has returned. */
int rdmany_sys_cq_waits_for_acks(void)
{
	return 0;
}

int rdmany_sys_create_qp(struct ibv_pd *pd, struct ibv_qp *qp, struct ibv_qp_init_attr *attr, uint32_t qpn)
{
	struct rdmany_obj *p, *s, *r, *q = NULL, *o = NULL;
	struct rdmany_pos *pos;
	uint32_t h = 0;
	int ret = 0;

	/* rdmany_tb's checks (the glue makes them too): unreliable and reliable connected, and unreliable datagram
	 * (the glue carries datagrams as its links' own operations, the engine's design notes section 24); a shared receive
	 * queue for the connected ones (section 23) */
	if ((attr->qp_type != IBV_QPT_UC && attr->qp_type != IBV_QPT_RC && attr->qp_type != IBV_QPT_UD) ||
	    (attr->srq && attr->qp_type == IBV_QPT_UD))
		return EOPNOTSUPP;
	/* with a shared receive queue the receive sizes are not the queue pair's (rdmany_tb clears them) */
	if (attr->srq)
		attr->cap.max_recv_wr = attr->cap.max_recv_sge = 0;
	if (!attr->send_cq || !attr->recv_cq || !qpn || qpn > 0xFFFFFF ||
	    attr->cap.max_send_wr > RDMANY_MAX_WR || attr->cap.max_recv_wr > RDMANY_MAX_WR ||
	    attr->cap.max_send_sge > RDMANY_MAX_SGE || attr->cap.max_recv_sge > RDMANY_MAX_SGE ||
	    attr->cap.max_inline_data > RDMANY_MAX_INLINE)
		return EINVAL;
	/* the kernel finds the domain and the queues by handle in the caller's context: another context's are not
	 * found */
	if (attr->send_cq->context != pd->context || attr->recv_cq->context != pd->context ||
	    (attr->srq && attr->srq->context != pd->context))
		return EINVAL;
	/* every queue pair may have asynchronous events: its count starts now */
	if (aev_add(qp))
		return ENOMEM;
	/* max_qp holds, as the module holds it on Linux (device-wide there; here, the device in this process, which has
	 * no kernel record): the query reports RDMANY_MAX_QP, and the next queue pair is refused with ENOMEM */
	pos = dev_pos(pd->context->device);
	pthread_mutex_lock(&g_obj_lock);
	p = obj_at(pd->handle, RDMANY_OBJ_PD, pd);
	s = obj_at(attr->send_cq->handle, RDMANY_OBJ_CQ, attr->send_cq);
	r = obj_at(attr->recv_cq->handle, RDMANY_OBJ_CQ, attr->recv_cq);
	if (attr->srq)
		q = obj_at(attr->srq->handle, RDMANY_OBJ_SRQ, attr->srq);
	if (!p || !s || !r || (attr->srq && !q)) {
		ret = EINVAL;
	} else if (pos && pos->nqps >= RDMANY_MAX_QP) {
		ret = ENOMEM;
	} else if (!(o = obj_new(RDMANY_OBJ_QP, qp, &h))) {
		ret = ENOMEM;
	} else {
		o->pos = pos;
		if (pos)
			pos->nqps++;
		o->state = IBV_QPS_RESET;
		o->type = attr->qp_type;
		o->sq_sig_all = attr->sq_sig_all;
		o->cap = attr->cap;
		o->cap.max_inline_data = RDMANY_MAX_INLINE;
		o->pd = pd->handle;
		o->scq = attr->send_cq->handle;
		o->rcq = attr->recv_cq->handle;
		p->uses++;
		s->uses++;
		r->uses++;
		if (q) {
			o->srq = attr->srq->handle;
			q->uses++;
		}
	}
	pthread_mutex_unlock(&g_obj_lock);
	if (ret) {
		aev_forget(qp);
		return ret;
	}
	/* what ibv_cmd_create_qp() and set_qp() (cmd_qp.c) fill; ibv_create_qp() itself adds nothing */
	qp->context = pd->context;
	qp->qp_context = attr->qp_context;
	qp->pd = pd;
	qp->send_cq = attr->send_cq;
	qp->recv_cq = attr->recv_cq;
	qp->srq = attr->srq;
	qp->qp_type = attr->qp_type;
	qp->state = IBV_QPS_RESET;
	qp->events_completed = 0;
	pthread_mutex_init(&qp->mutex, NULL);
	pthread_cond_init(&qp->cond, NULL);
	qp->handle = h;
	qp->qp_num = qpn;
	/* the capabilities granted, as the kernel gives them back: the sizes asked for, inline data up to the
	 * provider's limit */
	attr->cap.max_inline_data = RDMANY_MAX_INLINE;
	return 0;
}

/*
 * A queue pair's moves, unreliable connected [0], reliable connected [1] and unreliable datagram [2] (qp_kind):
 * whether a move is legal, the attributes it requires and those it allows besides (InfiniBand's rules, as
 * libibverbs/man/ibv_modify_qp.3 gives the required ones), after the kernel's table (qp_state_table in
 * drivers/infiniband/core/verbs.c). Every state may go to RESET with nothing else, and every state but RESET to
 * ERR. SQD and SQE are not offered: the engine has no draining state.
 */
struct rdmany_move {
	int ok;
	int req[3];
	int opt[3];
};

#define RDMANY_QP_INIT		(IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS)
/* a datagram queue pair: a QKey from INIT on, which RTR and RTS may change; no address, no access flags (a
 * datagram's address is the work request's handle), a send PSN at RTS that the engine keeps and does not use */
#define RDMANY_QP_INIT_UD	(IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_QKEY)
#define RDMANY_QP_RTR_OPT_UD	(IBV_QP_PKEY_INDEX | IBV_QP_QKEY)
#define RDMANY_QP_RTS_UD	IBV_QP_SQ_PSN
#define RDMANY_QP_RTS_OPT_UD	(IBV_QP_CUR_STATE | IBV_QP_QKEY)
#define RDMANY_QP_RTR_UC	(IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN)
#define RDMANY_QP_RTR_RC	(RDMANY_QP_RTR_UC | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER)
#define RDMANY_QP_RTR_OPT	(IBV_QP_ALT_PATH | IBV_QP_ACCESS_FLAGS | IBV_QP_PKEY_INDEX)
#define RDMANY_QP_RTS_UC	IBV_QP_SQ_PSN
#define RDMANY_QP_RTS_RC	(IBV_QP_SQ_PSN | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | \
				 IBV_QP_MAX_QP_RD_ATOMIC)
#define RDMANY_QP_RTS_OPT_UC	(IBV_QP_CUR_STATE | IBV_QP_ALT_PATH | IBV_QP_ACCESS_FLAGS | IBV_QP_PATH_MIG_STATE)
#define RDMANY_QP_RTS_OPT_RC	(RDMANY_QP_RTS_OPT_UC | IBV_QP_MIN_RNR_TIMER)
/* the attributes rdmany_tb takes at all: IB_QP_ATTR_STANDARD_BITS, up to IBV_QP_DEST_QPN */
#define RDMANY_QP_STANDARD	((IBV_QP_DEST_QPN << 1) - 1)

#define RDMANY_MOVE(req_uc, req_rc, req_ud, opt_uc, opt_rc, opt_ud) \
	{ .ok = 1, .req = { (req_uc), (req_rc), (req_ud) }, .opt = { (opt_uc), (opt_rc), (opt_ud) } }
#define RDMANY_LEAVE		[IBV_QPS_RESET] = RDMANY_MOVE(0, 0, 0, 0, 0, 0), [IBV_QPS_ERR] = RDMANY_MOVE(0, 0, 0, 0, 0, 0)

static const struct rdmany_move rdmany_moves[IBV_QPS_ERR + 1][IBV_QPS_ERR + 1] = {
	[IBV_QPS_RESET] = {
		[IBV_QPS_RESET] = RDMANY_MOVE(0, 0, 0, 0, 0, 0),	/* no move to ERR from here: the kernel's table has none */
		[IBV_QPS_INIT] = RDMANY_MOVE(RDMANY_QP_INIT, RDMANY_QP_INIT, RDMANY_QP_INIT_UD, 0, 0, 0),
	},
	[IBV_QPS_INIT] = {
		RDMANY_LEAVE,
		[IBV_QPS_INIT] = RDMANY_MOVE(0, 0, 0, RDMANY_QP_INIT, RDMANY_QP_INIT, RDMANY_QP_INIT_UD),
		[IBV_QPS_RTR] = RDMANY_MOVE(RDMANY_QP_RTR_UC, RDMANY_QP_RTR_RC, 0, RDMANY_QP_RTR_OPT, RDMANY_QP_RTR_OPT,
					    RDMANY_QP_RTR_OPT_UD),
	},
	[IBV_QPS_RTR] = {
		RDMANY_LEAVE,
		[IBV_QPS_RTS] = RDMANY_MOVE(RDMANY_QP_RTS_UC, RDMANY_QP_RTS_RC, RDMANY_QP_RTS_UD, RDMANY_QP_RTS_OPT_UC,
					    RDMANY_QP_RTS_OPT_RC, RDMANY_QP_RTS_OPT_UD),
	},
	[IBV_QPS_RTS] = {
		RDMANY_LEAVE,
		[IBV_QPS_RTS] = RDMANY_MOVE(0, 0, 0, RDMANY_QP_RTS_OPT_UC, RDMANY_QP_RTS_OPT_RC, RDMANY_QP_RTS_OPT_UD),
	},
	[IBV_QPS_SQD] = { RDMANY_LEAVE },
	[IBV_QPS_SQE] = { RDMANY_LEAVE },
	[IBV_QPS_ERR] = { RDMANY_LEAVE },
};

/* A queue pair type's column in rdmany_moves. */
static int qp_kind(enum ibv_qp_type type)
{
	return type == IBV_QPT_RC ? 1 : type == IBV_QPT_UD ? 2 : 0;
}

static int qp_move_ok(enum ibv_qp_state cur, enum ibv_qp_state next, enum ibv_qp_type type, int mask)
{
	const struct rdmany_move *m;
	int t = qp_kind(type);

	if ((unsigned int)cur > (unsigned int)IBV_QPS_ERR || (unsigned int)next > (unsigned int)IBV_QPS_ERR)
		return 0;
	/* a current state may be asserted only where a queue pair can be without its owner's knowing */
	if ((mask & IBV_QP_CUR_STATE) && cur != IBV_QPS_RTR && cur != IBV_QPS_RTS && cur != IBV_QPS_SQD &&
	    cur != IBV_QPS_SQE)
		return 0;
	m = &rdmany_moves[cur][next];
	if (!m->ok || (mask & m->req[t]) != m->req[t])
		return 0;
	return !(mask & ~(m->req[t] | m->opt[t] | IBV_QP_STATE));
}

/* An address on port 1, and a source GID that exists, as the kernel's core wants one: the uverbs layer checks the
 * port, and the GID cache answers EINVAL for an index beyond the table and ENODATA for an empty entry
 * (rdma_get_gid_attr in drivers/infiniband/core/cache.c). 0, or that errno. */
static int ah_check(const struct rdmany_pos *p, const struct ibv_ah_attr *ah)
{
	static const uint8_t zero[16];
	uint8_t gid[16];

	if (ah->port_num != 1)
		return EINVAL;
	if (!ah->is_global)
		return 0;
	if (ah->grh.sgid_index >= RDMANY_GIDS)
		return EINVAL;
	pos_gid(p, ah->grh.sgid_index, gid);
	return memcmp(gid, zero, sizeof(zero)) ? 0 : ENODATA;
}

/* 0, or the errno the kernel's core would give for these values. */
static int qp_values_check(const struct rdmany_pos *p, const struct ibv_qp_attr *a, int mask)
{
	int ret;

	if ((mask & IBV_QP_PORT) && a->port_num != 1)
		return EINVAL;
	if (mask & IBV_QP_AV) {
		if (!p)
			return EINVAL;
		ret = ah_check(p, &a->ah_attr);
		if (ret)
			return ret;
	}
	if (mask & IBV_QP_ALT_PATH) {
		if (!p || a->alt_port_num != 1 || a->alt_pkey_index >= 1)
			return EINVAL;
		ret = ah_check(p, &a->alt_ah_attr);
		/* Found good, it is refused all the same: the kernel's core takes an alternate path only between
		 * ports that speak InfiniBand (_ib_modify_qp in drivers/infiniband/core/verbs.c), and rdmany_tb's
		 * port speaks no protocol of the kernel's (no core capability: rdmanyk_port_immutable in its ibdev.c). */
		return ret ? ret : EINVAL;
	}
	return 0;
}

static void qp_store(struct rdmany_obj *o, const struct ibv_qp_attr *a, int mask)
{
	struct ibv_qp_attr *s = &o->attr;

	if (mask & IBV_QP_EN_SQD_ASYNC_NOTIFY)
		s->en_sqd_async_notify = a->en_sqd_async_notify;
	if (mask & IBV_QP_ACCESS_FLAGS)
		s->qp_access_flags = a->qp_access_flags;
	if (mask & IBV_QP_PKEY_INDEX)
		s->pkey_index = a->pkey_index;
	if (mask & IBV_QP_PORT)
		s->port_num = a->port_num;
	if (mask & IBV_QP_QKEY)
		s->qkey = a->qkey;
	if (mask & IBV_QP_AV)
		s->ah_attr = a->ah_attr;
	if (mask & IBV_QP_PATH_MTU)
		s->path_mtu = a->path_mtu;
	/* a reliable queue pair's timers and counts are kept and reported back; its first stage does not use them
	 * (a lost frame ends the queue pair), as rdmany_tb says of them */
	if (mask & IBV_QP_TIMEOUT)
		s->timeout = a->timeout;
	if (mask & IBV_QP_RETRY_CNT)
		s->retry_cnt = a->retry_cnt;
	if (mask & IBV_QP_RNR_RETRY)
		s->rnr_retry = a->rnr_retry;
	if (mask & IBV_QP_RQ_PSN)
		s->rq_psn = a->rq_psn;
	if (mask & IBV_QP_MAX_QP_RD_ATOMIC)
		s->max_rd_atomic = a->max_rd_atomic;
	if (mask & IBV_QP_ALT_PATH) {
		s->alt_ah_attr = a->alt_ah_attr;
		s->alt_pkey_index = a->alt_pkey_index;
		s->alt_port_num = a->alt_port_num;
		s->alt_timeout = a->alt_timeout;
	}
	if (mask & IBV_QP_MIN_RNR_TIMER)
		s->min_rnr_timer = a->min_rnr_timer;
	if (mask & IBV_QP_SQ_PSN)
		s->sq_psn = a->sq_psn;
	if (mask & IBV_QP_MAX_DEST_RD_ATOMIC)
		s->max_dest_rd_atomic = a->max_dest_rd_atomic;
	if (mask & IBV_QP_PATH_MIG_STATE)
		s->path_mig_state = a->path_mig_state;
	if (mask & IBV_QP_DEST_QPN)
		s->dest_qp_num = a->dest_qp_num;
}

/*
 * A controlled QKey (bit 31 set) is a privilege: the kernel's core refuses it with EPERM to a process without
 * CAP_NET_RAW unless the system's privileged-QKey mode is on (modify_qp in drivers/infiniband/core/uverbs_cmd.c).
 * A Mac has no such capability to test: the operator's word stands for the mode, RDMANY_PRIVILEGED_QKEY=1 in the
 * process's environment, read once. It protects nothing across a cable (a peer writes its own headers,
 * the engine's design notes section 24.6); it keeps a program's behaviour the same on both systems.
 */
#define RDMANY_QKEY_CONTROLLED	0x80000000u

static int g_priv_qkey;
static pthread_once_t g_priv_qkey_once = PTHREAD_ONCE_INIT;

static void priv_qkey_config(void)
{
	const char *v = getenv("RDMANY_PRIVILEGED_QKEY");

	g_priv_qkey = v && *v && atoi(v) == 1;
}

/* Checked as the kernel's core and rdmany_tb check it; on any fault nothing is kept, the state included. The
 * library sets ibv_qp's state itself once the whole operation (the engine's part too) has succeeded. */
int rdmany_sys_modify_qp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask)
{
	struct rdmany_sys_ctx *sys = rdmany_context_sys(qp->context);
	enum ibv_qp_state cur, next;
	struct rdmany_obj *o;
	int ret = 0;

	if (mask & ~RDMANY_QP_STANDARD)
		return EOPNOTSUPP;
	/* before the move is looked at, as the kernel's core takes the attributes before the driver checks it */
	if ((mask & IBV_QP_PORT) && attr->port_num != 1)
		return EINVAL;
	if ((mask & IBV_QP_QKEY) && (attr->qkey & RDMANY_QKEY_CONTROLLED)) {
		pthread_once(&g_priv_qkey_once, priv_qkey_config);
		if (!g_priv_qkey)
			return EPERM;
	}
	pthread_mutex_lock(&g_obj_lock);
	o = obj_at(qp->handle, RDMANY_OBJ_QP, qp);
	if (!o) {
		ret = EINVAL;
	} else {
		cur = (mask & IBV_QP_CUR_STATE) ? attr->cur_qp_state : o->state;
		next = (mask & IBV_QP_STATE) ? attr->qp_state : cur;
		if (cur != o->state || !qp_move_ok(cur, next, o->type, mask))
			ret = EINVAL;
		else
			ret = qp_values_check(sys ? sys->pos : NULL, attr, mask);
		if (!ret) {
			qp_store(o, attr, mask);
			o->state = next;
			/* out of the error state (only to RESET): a next entry into it is said again, as rdmany_tb says it */
			if (next != IBV_QPS_ERR)
				o->err_said = o->lastwqe_said = 0;
		}
	}
	pthread_mutex_unlock(&g_obj_lock);
	return ret;
}

int rdmany_sys_query_qp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask, struct ibv_qp_init_attr *init)
{
	struct rdmany_obj *o;
	struct ibv_qp_cap cap = {};
	int sq_sig_all = 0, ret = 0;

	/* as ibv_cmd_query_qp(): the attributes from IBV_QP_RATE_LIMIT on take another path, which this has not */
	if (mask & ~(IBV_QP_RATE_LIMIT - 1))
		return EOPNOTSUPP;
	pthread_mutex_lock(&g_obj_lock);
	o = obj_at(qp->handle, RDMANY_OBJ_QP, qp);
	if (!o) {
		ret = EINVAL;
	} else {
		*attr = o->attr;
		attr->qp_state = o->state;
		attr->cur_qp_state = o->state;
		attr->sq_draining = 0;
		attr->cap = o->cap;
		cap = o->cap;
		sq_sig_all = o->sq_sig_all;
	}
	pthread_mutex_unlock(&g_obj_lock);
	if (ret)
		return ret;
	init->qp_context = qp->qp_context;
	init->send_cq = qp->send_cq;
	init->recv_cq = qp->recv_cq;
	init->srq = qp->srq;
	init->cap = cap;
	init->qp_type = qp->qp_type;
	init->sq_sig_all = sq_sig_all;
	return 0;
}

/*
 * What ibv_cmd_destroy_qp() and ibv_cmd_destroy_srq() do with the kernel, done here (see struct rdmany_aev): once the
 * destruction is sure (the record found and freed under g_obj_lock, so that no event is put for the object any more),
 * the object's records not yet read are dropped from its context's descriptor, and the caller then waits until the
 * events read have been acknowledged (aev_wait), on the object's own mutex and condition, which
 * ibv_ack_async_event() signals. g_obj_lock held; returns the count read.
 */
static unsigned int aev_close(struct ibv_context *context, const void *obj)
{
	g_aev_closed_read = 0;
	verbs_darwin_async_close(context, (uintptr_t)obj, aev_closed);
	return g_aev_closed_read;
}

/* No lock of this file's held: the acknowledging thread takes none of them, but it may need the application's. */
static void aev_wait(pthread_mutex_t *mutex, pthread_cond_t *cond, const unsigned int *completed, unsigned int read)
{
	pthread_mutex_lock(mutex);
	while (*completed < read)
		pthread_cond_wait(cond, mutex);
	pthread_mutex_unlock(mutex);
}

int rdmany_sys_destroy_qp(struct ibv_qp *qp)
{
	struct rdmany_obj *o;
	unsigned int read = 0;
	int ret = 0;

	pthread_mutex_lock(&g_obj_lock);
	o = obj_at(qp->handle, RDMANY_OBJ_QP, qp);
	if (!o) {
		ret = EINVAL;
	} else {
		use_drop(o->pd, RDMANY_OBJ_PD);
		use_drop(o->scq, RDMANY_OBJ_CQ);
		use_drop(o->rcq, RDMANY_OBJ_CQ);
		if (o->srq)
			use_drop(o->srq, RDMANY_OBJ_SRQ);
		if (o->pos)
			o->pos->nqps--;
		obj_free(qp->handle);
		read = aev_close(qp->context, qp);
	}
	pthread_mutex_unlock(&g_obj_lock);
	if (!ret)
		aev_wait(&qp->mutex, &qp->cond, &qp->events_completed, read);
	return ret;
}

/*
 * Address handles (the engine's design notes, section 24), records as rdmany_tb's twins are: the glue has resolved the
 * address and keeps the engine's twin, which a datagram's send names; here, what the kernel's core and rdmany_tb
 * check and count. Port 1; with a GRH, a source GID entry inside the table that holds an address (a designated one
 * included) and a destination that is not the zero GID, each refused with EINVAL as rdmany_tb refuses them (the
 * glue says EINVAL for them before it asks); the handles of the device counted against max_ah (ENOMEM past it, the
 * device in this process here, which has no kernel record); a use of the domain held, so that ibv_dealloc_pd is
 * refused with EBUSY while a handle lives, as the kernel's core refuses it. Nothing of the cable is touched.
 */
int rdmany_sys_create_ah(struct ibv_pd *pd, struct ibv_ah *ah, struct ibv_ah_attr *attr)
{
	static const uint8_t zero[16];
	struct rdmany_sys_ctx *sys = rdmany_context_sys(pd->context);
	struct rdmany_obj *p, *o;
	struct rdmany_pos *pos;
	uint8_t gid[16];
	uint32_t h = 0;
	int ret = 0;

	if (!sys)
		return ENODEV;
	pos = sys->pos;
	if (attr->port_num != 1)
		return EINVAL;
	if (attr->is_global) {
		if (attr->grh.sgid_index >= RDMANY_GIDS || !memcmp(attr->grh.dgid.raw, zero, sizeof(zero)))
			return EINVAL;
		pos_gid(pos, attr->grh.sgid_index, gid);
		if (!memcmp(gid, zero, sizeof(zero)))
			return EINVAL;
	}
	pthread_mutex_lock(&g_obj_lock);
	p = obj_at(pd->handle, RDMANY_OBJ_PD, pd);
	if (!p) {
		ret = EINVAL;
	} else if (pos->nahs >= RDMANY_MAX_AH) {
		ret = ENOMEM;
	} else if (!(o = obj_new(RDMANY_OBJ_AH, ah, &h))) {
		ret = ENOMEM;
	} else {
		o->pd = pd->handle;
		o->pos = pos;
		pos->nahs++;
		p->uses++;
	}
	pthread_mutex_unlock(&g_obj_lock);
	if (ret)
		return ret;
	/* what ibv_cmd_create_ah() fills; the glue and ibv_create_ah() set the domain */
	ah->handle = h;
	ah->context = pd->context;
	return 0;
}

int rdmany_sys_destroy_ah(struct ibv_ah *ah)
{
	struct rdmany_obj *o;
	int ret = 0;

	pthread_mutex_lock(&g_obj_lock);
	o = obj_at(ah->handle, RDMANY_OBJ_AH, ah);
	if (!o) {
		ret = EINVAL;
	} else {
		use_drop(o->pd, RDMANY_OBJ_PD);
		if (o->pos)
			o->pos->nahs--;
		obj_free(ah->handle);
	}
	pthread_mutex_unlock(&g_obj_lock);
	return ret;
}

/*
 * Shared receive queues (the engine's design notes, section 23), records as rdmany_tb's are: the queue itself lives in the
 * engine (the glue's twin), here what the kernel's core and rdmany_tb check, count and say. Basic queues only, no
 * resize; max_wr from 1 to RDMANY_MAX_WR and max_sge at most RDMANY_MAX_SGE (EINVAL), max_srq per device (ENOMEM);
 * a use of the domain held; the limit armed by modify (EINVAL above max_wr), disarmed when it fires
 * (rdmany_sys_srq_event), as query reports it; destruction refused with EBUSY while queue pairs are attached, as the
 * kernel's core refuses it, and otherwise waiting for the queue's events read to be acknowledged.
 */
int rdmany_sys_create_srq(struct ibv_pd *pd, struct ibv_srq *srq, struct ibv_srq_init_attr *attr)
{
	struct rdmany_pos *pos = dev_pos(pd->context->device);
	struct rdmany_obj *p, *o;
	uint32_t h = 0;
	int ret = 0;

	if (!attr->attr.max_wr || attr->attr.max_wr > RDMANY_MAX_WR || attr->attr.max_sge > RDMANY_MAX_SGE)
		return EINVAL;
	if (aev_add(srq))
		return ENOMEM;
	pthread_mutex_lock(&g_obj_lock);
	p = obj_at(pd->handle, RDMANY_OBJ_PD, pd);
	if (!p) {
		ret = EINVAL;
	} else if (pos && pos->nsrqs >= RDMANY_MAX_SRQ) {
		ret = ENOMEM;
	} else if (!(o = obj_new(RDMANY_OBJ_SRQ, srq, &h))) {
		ret = ENOMEM;
	} else {
		o->pd = pd->handle;
		o->pos = pos;
		o->max_wr = attr->attr.max_wr;
		o->max_sge = attr->attr.max_sge ? attr->attr.max_sge : 1;
		o->limit = 0;			/* verbs ignores the limit at creation */
		if (pos)
			pos->nsrqs++;
		p->uses++;
	}
	pthread_mutex_unlock(&g_obj_lock);
	if (ret) {
		aev_forget(srq);
		return ret;
	}
	/* what ibv_cmd_create_srq() fills; ibv_create_srq() sets the domain, the context and the event counts again */
	srq->handle = h;
	srq->context = pd->context;
	srq->pd = pd;
	srq->events_completed = 0;
	pthread_mutex_init(&srq->mutex, NULL);
	pthread_cond_init(&srq->cond, NULL);
	attr->attr.max_sge = attr->attr.max_sge ? attr->attr.max_sge : 1;
	attr->attr.srq_limit = 0;
	return 0;
}

int rdmany_sys_modify_srq(struct ibv_srq *srq, struct ibv_srq_attr *attr, int mask)
{
	struct rdmany_obj *o;
	int ret = 0;

	if (mask & ~(IBV_SRQ_MAX_WR | IBV_SRQ_LIMIT))
		return EOPNOTSUPP;
	if (mask & IBV_SRQ_MAX_WR)
		return EINVAL;			/* no resize: the device never says IBV_DEVICE_SRQ_RESIZE */
	pthread_mutex_lock(&g_obj_lock);
	o = obj_at(srq->handle, RDMANY_OBJ_SRQ, srq);
	if (!o)
		ret = EINVAL;
	else if ((mask & IBV_SRQ_LIMIT) && attr->srq_limit > o->max_wr)
		ret = EINVAL;
	else if (mask & IBV_SRQ_LIMIT)
		o->limit = attr->srq_limit;
	pthread_mutex_unlock(&g_obj_lock);
	return ret;
}

int rdmany_sys_query_srq(struct ibv_srq *srq, struct ibv_srq_attr *attr)
{
	struct rdmany_obj *o;
	int ret = 0;

	pthread_mutex_lock(&g_obj_lock);
	o = obj_at(srq->handle, RDMANY_OBJ_SRQ, srq);
	if (!o) {
		ret = EINVAL;
	} else {
		attr->max_wr = o->max_wr;
		attr->max_sge = o->max_sge;
		attr->srq_limit = o->limit;
	}
	pthread_mutex_unlock(&g_obj_lock);
	return ret;
}

int rdmany_sys_destroy_srq(struct ibv_srq *srq)
{
	struct rdmany_obj *o;
	unsigned int read = 0;
	int ret = 0;

	pthread_mutex_lock(&g_obj_lock);
	o = obj_at(srq->handle, RDMANY_OBJ_SRQ, srq);
	if (!o) {
		ret = EINVAL;
	} else if (o->uses) {
		ret = EBUSY;			/* queue pairs are attached */
	} else {
		use_drop(o->pd, RDMANY_OBJ_PD);
		if (o->pos)
			o->pos->nsrqs--;
		obj_free(srq->handle);
		read = aev_close(srq->context, srq);
	}
	pthread_mutex_unlock(&g_obj_lock);
	if (!ret)
		aev_wait(&srq->mutex, &srq->cond, &srq->events_completed, read);
	return ret;
}

/*
 * The asynchronous events the glue raises for the engine (rdmany_sys.h), checked as rdmany_tb checks them before the
 * kernel delivers them (its rdmanyk_qp_event, rdmanyk_srq_event), so that this end says only what a card's driver could:
 *   LAST_WQE_REACHED                      a queue pair with a shared receive queue whose record says the error state,
 *                                         once per entry into it
 *   QP_FATAL, QP_ACCESS_ERR, QP_REQ_ERR   a queue pair whose record says the error state, one of them once per entry
 *                                         into it
 *   SRQ_LIMIT_REACHED                     a shared receive queue whose limit is armed, which disarms it
 * Anything else: EINVAL. The record is kept true by the glue (rdmany_mirror_error moves a queue pair the engine failed
 * to the error state here first). The event goes on the object's context's asynchronous descriptor, under g_obj_lock,
 * so that a destruction that has freed the record has already taken the object's unread records off it.
 */
int rdmany_sys_qp_event(struct ibv_qp *qp, int event)
{
	struct rdmany_obj *o;
	int ret = EINVAL;

	pthread_mutex_lock(&g_obj_lock);
	o = obj_at(qp->handle, RDMANY_OBJ_QP, qp);
	if (o && o->state == IBV_QPS_ERR) {
		switch (event) {
		case IBV_EVENT_QP_LAST_WQE_REACHED:
			if (o->srq && !o->lastwqe_said) {
				o->lastwqe_said = 1;
				ret = 0;
			}
			break;
		case IBV_EVENT_QP_FATAL:
		case IBV_EVENT_QP_ACCESS_ERR:
		case IBV_EVENT_QP_REQ_ERR:
			if (!o->err_said) {
				o->err_said = 1;
				ret = 0;
			}
			break;
		default:
			break;
		}
	}
	if (!ret && !(ret = verbs_darwin_async_event(qp->context, (uintptr_t)qp, (enum ibv_event_type)event)))
		aev_written(qp);
	pthread_mutex_unlock(&g_obj_lock);
	return ret;
}

int rdmany_sys_srq_event(struct ibv_srq *srq, int event)
{
	struct rdmany_obj *o;
	int ret = EINVAL;

	pthread_mutex_lock(&g_obj_lock);
	o = obj_at(srq->handle, RDMANY_OBJ_SRQ, srq);
	if (o && event == IBV_EVENT_SRQ_LIMIT_REACHED && o->limit) {
		o->limit = 0;
		ret = 0;
	}
	if (!ret && !(ret = verbs_darwin_async_event(srq->context, (uintptr_t)srq, (enum ibv_event_type)event)))
		aev_written(srq);
	pthread_mutex_unlock(&g_obj_lock);
	return ret;
}

/* This side raises them (above): the glue offers shared receive queues. */
int rdmany_sys_obj_events(struct ibv_context *context)
{
	(void)context;
	return 1;
}

/* The datagram counts (rdmany_sys.h): a Mac has no place to show them to another process (no device attributes, no
 * port counters); the glue then stops reporting them. A process reads its own with RDMANY_DEBUG=1 (the closing
 * statistics) and in the line each datagram queue pair that dropped anything says when it is destroyed. */
int rdmany_sys_ud_counts(struct rdmany_sys_cable *cable, const uint64_t count[RDMANY_UD_NCOUNTS])
{
	(void)cable;
	(void)count;
	return EOPNOTSUPP;
}

/* ---- the cable ---------------------------------------------------------------------------------- */

struct rdmany_sys_cable {
	struct rdmany_pos *pos;
	int armed;
};

/*
 * A program opens only the transport it uses. A cable on our extension's rings opens nothing else: no socket on the
 * cable's IP interface, no file, no thread, nothing of Apple's RDMA, whatever RDMANY_MAC_LINK says and whether or
 * not the Mac has Apple's RDMA. (Until 2026-12-01 an end on the rings also said "the rings" on the meeting of the
 * link over Apple's RDMA, through a datagram socket on that interface, so that a far Mac set to Apple's link would
 * learn why the two do not meet. It brought that path's troubles into every program on a Thunderbolt 5 Mac: the
 * Local Network permission, an interface in the Thunderbolt Bridge with no address, a line where it could not
 * speak. The far end says it by itself now: its link's line after a few seconds of silence names this cause and
 * what to set, tblink_uc.c.) The glue's `make check` refuses a seam that reaches for that meeting again.
 */

/* Nothing of the cable is touched: the engine's link opens it (tbk_open: the extension's user client, its rings,
 * its paths), or the simulated link its files, when the engine's device is opened. */
struct rdmany_sys_cable *rdmany_sys_cable_open(struct ibv_device *dev)
{
	struct rdmany_pos *pos = dev_pos(dev);
	struct rdmany_sys_cable *c;

	if (!pos) {
		errno = ENODEV;
		return NULL;
	}
	/* the link is opened by its position in the common order: it must still be the cable that was listed */
	if (!rdmany_present(pos)) {
		fprintf(stderr, "rdmany: %s: the cable is no longer where it was when the devices were listed (unplugged, "
			"or the cables changed): list the devices again\n", pos->name);
		errno = ENODEV;
		return NULL;
	}
	c = calloc(1, sizeof(*c));
	if (!c) {
		errno = ENOMEM;
		return NULL;
	}
	c->pos = pos;
	/* The extension's link names the device in the lines a user reads (a cable held by another process, a lane left
	 * parked there), as the Linux link does with the name its glue hands it (rc->name). Its spec is the position alone,
	 * so the name is told by the cable's key and this end, before the link opens. Apple's link and the simulated one
	 * are not the extension's. */
	if (!pos->w.sim && !pos->w.apple)
		rdmany_link_tb_macos_name(pos->w.key, pos->w.end, pos->name);
	return c;
}

void rdmany_sys_cable_close(struct rdmany_sys_cable *cable)
{
	free(cable);	/* the engine's link has closed its user client, and the extension released everything */
}

/* The Mac link's name for the cable: its position in the common order ("<index>"; a ring pair is "<index>@<hop>",
 * which the striped link makes from its lane list: RDMANY_LANES, or its default "-,11"), or the simulated end's
 * port. A lane of the link is reported lost as "<name>@<tag>", which the glue takes for the link's own name. Digits
 * only (pos_fill writes it with "%u"): never the '+' that joins the names of a joined link's cables. */
const char *rdmany_sys_cable_spec(const struct rdmany_sys_cable *cable)
{
	return cable->pos->spec;
}

/*
 * What a join is decided on (rdmany_sys.h, rdmany_join.h), from the position's record and one walk of the registry:
 *   present        the cable is still listed where it was (rdmany_present: the same position, end, name and pair of
 *                  domain UUIDs), as the port's state says;
 *   peer_vendor,   0 and 0, not known: the registry's XDomain link shows the far end's "Domain UUID" and "Max Hop
 *   peer_device    ID", and no property of it read so far is known to carry the vendor and model the far end
 *                  announces, so the glue compares nothing here and the stripe's lane word decides;
 *   peer           the far end's domain UUID as the registry prints it (the XDomain link's "Domain UUID"); simulated,
 *                  "sim port <peer>";
 *   key            the Mac link's scan's key, "<lower domain UUID>|<higher>", exactly (tbk_scan): the string its own
 *                  list of cables is sorted by and the cable's name byte is the hash of, which a Linux end computes
 *                  alike from the same two UUIDs (rdmany_link_linux_rc_name); simulated, "sim:<lower port>|<higher port>",
 *                  which the two ends of a simulated cable compute alike;
 *   fabric         the cable's name byte as the Mac link gives it to the engine (the simulated link: the cable's
 *                  number in RDMANY_SIM_GROUP);
 *   end, peer_end  as rdmany_sys_context_init numbers them: 1 and 2 by the domain UUIDs, the ports on a simulated
 *                  cable.
 * Nothing of the cable is opened: the walk opens nothing (rdmany_link_tb_macos_scan).
 */
void rdmany_sys_cable_facts(const struct rdmany_sys_cable *cable, struct rdmany_join_pos *f)
{
	struct rdmany_pos *pos = cable->pos;

	f->present = rdmany_present(pos);
	f->peer_vendor = 0;
	f->peer_device = 0;
	snprintf(f->peer, sizeof(f->peer), "%s", pos->w.far);
	snprintf(f->key, sizeof(f->key), "%s", pos->w.key);
	f->cable_id = pos->w.cable_id;
	if (pos->w.sim) {
		f->end = pos->w.port;
		f->peer_end = pos->w.peer;
	} else {
		f->end = pos->w.end;
		f->peer_end = 3 - pos->w.end;
	}
}

/* The Mac link needs no word here: its open asks the extension for the rings, programs the paths and activates
 * them at once (SETUP, OPEN_TX, OPEN_RX, ACTIVATE in tbk_open), and the glue opens it just after this. The
 * simulated link has no paths. Kept for the record only. */
void rdmany_sys_cable_arm(struct rdmany_sys_cable *cable)
{
	__atomic_store_n(&cable->armed, 1, __ATOMIC_RELEASE);
}

/*
 * The engine's back end for the cable. The glue asks for the striped one unless the lane list (RDMANY_LANES)
 * names one ring pair (provider.c, trunk_device), and the stripe (link_stripe.c) opens the lanes of the list, the
 * first required and the others optional; with no list its default "-,11" cut to what the first lane's driver
 * advises, and the Mac link advises two (lanes_dflt 2, tb_link_macos.c). With two: the plain ring pair, on the cable's
 * first service (channel 0), and the one of wire hop 11, which the Mac link opens on the cable's second service
 * (channel 1) since this process's first lane holds the first (tb_link_macos.c). The extension offers the two as the
 * services ai_maurienne_rdma_anywhere_tb_Lane0 and _Lane1. The stripe keeps the second only where the peer's word says its rings add (lanes by peer: an AMD host), keeps this
 * end's own data on the first (RDMANY_LINK_CAP_RATE_SHARED from the Mac link, the coordinator's policy of 2026-11-29:
 * tbk_advise; RDMANY_LANES_SPREAD=1 spreads it too), and lets the second go toward another Mac before anything
 * crosses it. Measured on 2026-11-29: between two M1 Macs two gave nothing; from an AMD host into an M1 Mac, 1 MiB
 * at 2.31 against 1.20 GB/s.
 *
 * Two lanes asked cannot always be had; the link then goes on with one, with one line saying why:
 *   - the extension offers this cable no second service (no Lane1 service under it): with no
 *     list, the plain back end is returned here at once (a line only under RDMANY_DEBUG). A list
 *     given is opened as asked: the stripe leaves out what does not open, the Mac link saying why;
 *   - the second service is there and cannot be claimed (another process holds it, a lane parked there under
 *     another geometry): the Mac link says why in one line, and the stripe goes on with the first lane (it says
 *     "one lane left" and hands out the plain link).
 * Neither a second lane nor its fallback ever reaches another cable than the first lane's: the Mac link refuses a
 * named ring pair at a position where this process's other lane holds another cable (tbk_same_cable), and the
 * position itself is checked against the listing when the cable is opened (rdmany_sys_cable_open).
 *
 * A joined link (RDMANY_JOIN_DEVICES: striped is RDMANY_SYS_JOINED, asked on its first cable) always gets the
 * striped back end, whatever the first cable offers: only the stripe takes a name of several cables ("0+1"), and it
 * opens each cable's lanes of the list, the first lane of every cable on that cable's first service. Toward a host
 * whose rings add (an AMD host) a cable's second lane is held for the peer to send on; this end's own data goes on
 * each cable's first lane (RDMANY_LINK_CAP_RATE_SHARED: its ring pairs do not add, its cables, two host interfaces, do).
 */
const struct rdmany_backend_ops *rdmany_sys_backend(const struct rdmany_sys_cable *cable, int striped)
{
	const char *lanes = getenv("RDMANY_LANES");

	if (cable->pos->w.sim)
		return striped ? &rdmany_backend_sim_lanes : &rdmany_backend_sim;
	/* Apple's RDMA: one lane, the link over its device's queue pairs; no join of such cables is built (the
	 * joined name is refused by that link at its open, with a line) */
#ifdef RDMANY_APPLE_LINK
	if (cable->pos->w.apple)
		return &rdmany_backend_tbuc;
#endif
	if (striped == RDMANY_SYS_JOINED)
		return &rdmany_backend_tb_lanes;
	if (!striped)
		return &rdmany_backend_tb;
	if (!(lanes && *lanes) && !__atomic_load_n(&cable->pos->second, __ATOMIC_RELAXED)) {
		/* no list: one lane is the Mac link's default (lanes_dflt 1), so nothing to say; under RDMANY_DEBUG,
		 * that this cable has no second channel either */
		if (getenv("RDMANY_DEBUG") && atoi(getenv("RDMANY_DEBUG")))
			fprintf(stderr, "rdmany: %s: one lane (one ring pair) on this cable: the rdmany_tb extension offers it no "
				"second channel (no service ai_maurienne_rdma_anywhere_tb_Lane1 under this cable)\n", cable->pos->name);
		return &rdmany_backend_tb;
	}
	return &rdmany_backend_tb_lanes;
}

const struct rdmany_backend_ops *rdmany_sys_route_backend(void)
{
	return simulated() ? &rdmany_backend_sim_route : &rdmany_backend_tb_route;
}

/*
 * The route layer numbers its cables in its lower link's order: the extension's cables as RDMANY_DEVICES lists
 * them (all, in the common order, when it is unset), or the simulated ports of RDMANY_SIM. That variable is made
 * to list exactly the node's cables, in the glue's order, before the first routed device opens, which is what the
 * Linux side tells its link (rdmany_link_tb_linux_dev_cables). The device list of this file reads neither again. 0, or an
 * errno when the list cannot be made so: E2BIG when it does not fit (more cables than the route layer takes, or
 * names too long for the variable), setenv()'s errno when the variable cannot be set; the glue then takes no route.
 */
int rdmany_sys_route_cables(struct rdmany_sys_cable *const *cables, int n)
{
	const char *var = simulated() ? "RDMANY_SIM" : "RDMANY_DEVICES", *cur;
	char want[256];
	size_t at = 0;
	int k, e;

	if (n > RDMANY_ROUTE_MAX) {
		fprintf(stderr, "rdmany: %d cables for the node; the route layer takes %d: no route is taken\n", n,
			RDMANY_ROUTE_MAX);
		return E2BIG;
	}
	want[0] = 0;
	for (int i = g_sim.on ? -1 : 0; i < n; i++) {
		/* the simulation's directory first, then the cables' names */
		if (i < 0)
			k = snprintf(want, sizeof(want), "%s:", g_sim.dir);
		else
			k = snprintf(want + at, sizeof(want) - at, "%s%s", i ? "," : "", cables[i]->pos->spec);
		if (k < 0 || (size_t)k >= sizeof(want) - at) {
			fprintf(stderr, "rdmany: the node's cables do not fit in %s: no route is taken\n", var);
			return E2BIG;
		}
		at += (size_t)k;
	}
	cur = getenv(var);
	if (cur && !strcmp(cur, want))
		return 0;
	if (!g_sim.on && cur && *cur)
		fprintf(stderr, "rdmany: RDMANY_DEVICES=%s becomes %s: with routing the node's cables are the devices of "
			"RDMANY_ROUTE_DEVICES, in that order\n", cur, want);
	if (setenv(var, want, 1)) {
		e = errno ? errno : ENOMEM;
		fprintf(stderr, "rdmany: %s=%s could not be set (%s): no route is taken\n", var, want, strerror(e));
		return e;
	}
	return 0;
}

/* ---- the end of a process whose link is lost ------------------------------------------------------- */

/* A Mac exits where Linux aborts: macOS writes a crash report for every abort(), and a lost link is no crash of
 * the program. _exit takes no lock, runs no handler of the application, cleans nothing up and does not return
 * (rdmany_sys.h). */
void rdmany_sys_stop_process(void)
{
	_exit(RDMANY_EXIT_LINK_LOST);
}
