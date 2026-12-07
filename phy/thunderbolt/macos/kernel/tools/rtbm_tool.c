/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rtbm_tool - user-level trials of the Mac kernel extension rdmany_tb (bundle rdmany_tb.kext, interface 4,
 * ../rdmany_tb-macos-abi.h): one command per trial of the extension's test ladder. IOKit and
 * CoreFoundation only. No command needs a privilege except `teardown` and `router`.
 *
 * Build, on the Mac, in this directory (Apple clang 15 or later; no warning expected):
 *   xcrun --sdk macosx clang -std=gnu11 -O2 -Wall -Wextra -o rtbm_tool rtbm_tool.c -framework IOKit -framework CoreFoundation
 *
 * Arguments. <cable>: the cable's number in the order both ends compute (the pair of Thunderbolt domain
 * UUIDs, as the library numbers its links). [ch]: the channel, 0 (default) or 1 (the cable's second ring
 * pair). <mode>: kmed (kernel-mediated) or ring.
 *
 *   list                        every lane service, from the registry alone: no user client is opened. Its
 *                               state is published at each change of the lane's state; its tx_pending is
 *                               the count AT THE LAST UPDATE (a claim, a release, a change of state, a
 *                               janitor pass: every 50 ms to 1 s while a lane is parked), not a live count:
 *                               `info` (INFO) is live. untested=1 (-1: the property is missing): the
 *                               running system is not one the extension was tried on (it attached all the
 *                               same), and a "#" line asks for a report
 *   info  <cable> [ch]          INFO, every field (no claim)
 *   maps  <cable> [ch] <mode>   claim; MAP of every type the level allows, each other type refused; a second
 *                               MAP of a type refused; the system's own mapping call refused; UNMAP of each,
 *                               a second UNMAP "not found". With --wait-peer S: once heard (ring mode: after
 *                               the unlock) the same again at that level
 *   quiet <cable> [ch] <mode>   the quiet stage, no peer: kmed, one frame accepted, a second "busy", a burst
 *                               refused; ring, UNLOCK refused before anything is heard, one transmit POST
 *                               accepted, a second "busy"; the kernel's own view of the rings (F1). With
 *                               --wait-peer S (a peer started meanwhile by the caller): heard; kmed, a burst
 *                               accepted; ring, the unlock, frames written by this process, the kernel's
 *                               loads of the index words against this tool's counts (F2)
 *   revoke <cable> [ch]         ring mode, NEEDS A PEER: two children in turn. The first is heard, unlocks,
 *                               maps the transmit register page, asks REVOKE_REGS and then stores once on
 *                               purpose into the removed page: it must end by SIGBUS or SIGSEGV (F3). The
 *                               second does the same but tests link_alive first, as the library does, makes
 *                               no store, and must end with status 0. Then the lane's state from the registry
 *   hold  <cable> [ch] <mode>   claim, hear the peer if there is one (--hear S, default 5), queue --frames N
 *                               (default 8; one while quiet) toward it, print READY and wait for a signal: the
 *                               owner a ladder kills. --go FILE: queue only once FILE exists. --stream: send
 *                               continuously instead. --seconds S: end by itself after S seconds
 *   sink  <cable> [ch] <mode>   the peer of the others: claim, probe until heard, answer every probe, take and
 *                               give back every frame for --seconds S (default 30), close
 *   adopt <cable> [ch] <mode>   claim with hold's geometry: "adopted" expected, then the pending count polled
 *                               every 2 ms up to --wait-ms N (default 5000), as the library does.
 *                               --other-geometry: another ring size, "exclusive access" (busy) expected
 *   teardown <cable> [ch]       the administrator's teardown of a lane nobody owns: ROOT ONLY; the ladder
 *                               never calls it
 *
 * The router at a cable (selectors 13 to 15: CFG_READ, CFG_WRITE, PORTS; never PATH_OPEN or PATH_CLOSE). ROOT
 * ONLY: each command opens the cable's channel 0 service without a claim (any lane state; a lane owned by another
 * process stays its own), reads INFO, asks UNLOCK ROUTER and says plainly why the extension refuses it (this process
 * not root; router access off in the property list: both answer not-privileged). <route>: 0 only, the router at the
 * cable (the extension's calls pass route 0 to the family; another route is refused before anything is opened).
 * <adapter>: an adapter number of that router (the cable's lane adapter is `list`'s lane_port, `info`'s
 * lane_port_number). <space>: 0 hops, 1 adapter, 2 router, 3 counters. <dword>: a dword offset in that space.
 *   router ports <cable>        PORTS: every adapter (number, type as the USB4 adapter types, state, hop limits);
 *                               for each lane adapter, read only, its USB4 port capability found by following the
 *                               adapter's capability chain (ADP_CS_1, then each header's next pointer, at most 16),
 *                               PORT_CS_18 and PORT_CS_19; then the pulse line of this cable's link reset
 *   router read <cable> <route> <adapter> <space> <dword> [count]
 *                               CFG_READ of `count` dwords (default 1, at most 64) from <dword>
 *   router write <cable> <route> <adapter> <space> <dword> <value> --yes
 *                               CFG_READ, CFG_WRITE of <value> to that one dword, CFG_READ; refused without --yes
 *   router pulse <cable> <route> <adapter> <dword> <bit> <ms> [--relink S] [--yes]
 *                               a link reset from software, in the adapter space (1): CFG_READ of <dword>; refused
 *                               if <bit> (0..31) reads 1 already; CFG_WRITE of the word with the bit set; one sleep
 *                               of <ms> (1..1000); CFG_WRITE of the word as read (the bit clear), made in every case,
 *                               a refused set or a signal included; CFG_READ. Every value and answer is printed
 *                               ("pulse step=..." lines, times from the set). Without --yes only the downstream port
 *                               reset of the cable's own lane adapter: <adapter> the service's lane adapter, <dword>
 *                               its USB4 port capability (found as by `ports`) + 19 (PORT_CS_19), <bit> 0. When the
 *                               write-back or the read finds the service gone (the link went: on an M1 Mac the
 *                               write-back 12 ms after the set found it so), it waits up to --relink S (default 10, at most
 *                               120, 0 not at all) for the cable's next service (the same pair of domain UUIDs), opens
 *                               it, unlocks ROUTER and reads the register once. PASS: the set answered success and the
 *                               bit reads 0 at the end (on the same service, or on the next one).
 *                               On an M1 Mac, `rtbm_tool router pulse <cable> 0 1 39 0 10` (lane adapter 1,
 *                               PORT_CS_19 at dword 39, the USB4 port capability being at 20, bit 0, 10 ms) is the
 *                               pulse seen on the bench to take the link down and bring it back within 2 s, four
 *                               times out of four
 *
 * Options of every command that claims: --hop N (the wire hop both ways; 0, the default, the first free from 8,
 * as the library), --ring N (default 256), --e2e N (end-to-end flow control, bit 0 transmit ring, bit 1 receive
 * ring; default 3, the library's; both ends must agree), --eager (the eager claim, RTBM_CLAIM_EAGER: teardown at
 * close, grants at once), --limit S (the command's own time bound; each command has a default).
 *
 * A PEER is any process at the other end of the cable that holds a lane on the same wire hop and sends at least
 * one frame: `rtbm_tool sink` where this extension runs, or a process of the library (its hello frames are
 * frames to this tool; before its own handshake it ignores this tool's frames). This tool's frames carry
 * "RTBM", a kind (probe, reply, data) and a number in their first 16 bytes.
 *
 * hold and sink, kernel-mediated, end with a "# probe" line: the status page's probe words, where the family ran
 * the extension's receive completions since the service started (only those during the claims' posting bursts are
 * looked at, and the words are as of the last claim).
 *
 * Output: one line per check, "ok", "FAIL" or "UNTESTED" (a rule the setting did not let the tool exercise),
 * then "PASS <command>" or "FAIL <command>". Lines starting "#" are information; READY, HEARD, WAITING,
 * ADOPTED, DRAINED mark the moments a ladder waits for. Status: 0 the expected outcome, 1 any other, 2 usage.
 *
 * Register pages: the only access this tool makes is the library's, an aligned 32-bit store of a whole index
 * word at RTBM_INDEX_OFFSET of its own ring, through the uncached mapping the extension made, after a test of
 * link_alive and of the service's end; `revoke` makes its one store into a page it has just had removed, on
 * purpose. It never loads from a register page.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <dispatch/dispatch.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../rdmany_tb-macos-abi.h"

extern char **environ;

#define MAX_CABLES      8
#define FRAME_MAGIC     0x4D425452u     /* "RTBM" as the first word of this tool's frames */
#define PROBE_BYTES     64u
#define NS              1000000000ull

/* the host interface's descriptor (public layout): address, word, a zero word */
struct desc {
	uint64_t addr;
	uint32_t word;
	uint32_t zero;
};
#define D_LEN(w)        ((w) & 0xFFFu)
#define D_EOF(c)        ((uint32_t)(c) << 12)
#define D_SOF(c)        ((uint32_t)(c) << 16)
#define D_CRC           (1u << 20)
#define D_DONE          (1u << 21)
#define D_POSTED        (1u << 22)      /* set by software; on a receive write-back: buffer overrun */

enum { K_PROBE = 1, K_REPLY = 2, K_DATA = 3 };
struct frame_head {
	uint32_t magic, kind, seq, pid;
};

struct opts {
	int cable, channel;
	uint32_t mode, hop, ring, e2e;
	int eager, stream, other;
	unsigned limit, wait_peer, seconds, hear, frames, wait_ms;
	const char *go;
};

static volatile sig_atomic_t g_stop;    /* 1: SIGTERM or SIGINT; 2: the command's limit */
static int g_gone;                      /* the lane's service was terminated (atomic builtins) */
static int g_fail;

/* ---- small helpers ------------------------------------------------------------------------ */

static uint64_t now_ns(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void nap_us(unsigned us)
{
	struct timespec t = { (time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L };
	nanosleep(&t, NULL);
}

static void fence(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb st" ::: "memory");       /* descriptors reach memory before the index store */
#else
	__sync_synchronize();
#endif
}

static void say(const char *m)
{
	ssize_t w = write(1, m, strlen(m));     /* from a signal handler or a notification thread */
	(void)w;
}

static void on_signal(int sig)
{
	if (sig != SIGALRM) {
		g_stop = 1;
		return;
	}
	if (g_stop == 2)
		_exit(1);                       /* the orderly end did not come within 5 s */
	g_stop = 2;
	say("TIMEOUT: the command's limit was reached\n");
	alarm(5);
}

static const char *rname(kern_return_t r)
{
	switch (r) {
	case KERN_SUCCESS: return "success";
	case kIOReturnBusy: return "busy";
	case kIOReturnExclusiveAccess: return "exclusive-access";
	case kIOReturnNotResponding: return "not-responding";
	case kIOReturnOffline: return "offline";
	case kIOReturnNotAttached: return "not-attached";
	case kIOReturnNotPermitted: return "not-permitted";
	case kIOReturnNotPrivileged: return "not-privileged";
	case kIOReturnBadArgument: return "bad-argument";
	case kIOReturnNotFound: return "not-found";
	case kIOReturnNoSpace: return "no-space";
	case kIOReturnNoMemory: return "no-memory";
	case kIOReturnUnsupported: return "unsupported";
	case kIOReturnNotReady: return "not-ready";
	case kIOReturnNoResources: return "no-resources";
	case kIOReturnUnderrun: return "answer-too-short";
	default: return "other";
	}
}

static const char *stname(uint64_t s)
{
	static const char *const n[] = { "none", "setup", "rings", "quiet", "heard", "parked", "stopped", "destroyed",
					 "lost", "leaked" };
	return s < sizeof(n) / sizeof(n[0]) ? n[s] : "unknown";
}

static const char *const mem_name[RTBM_MEM_TYPES] = { "tx", "rx", "status", "tx-desc", "tx-regs", "rx-desc", "rx-regs",
						      "tx-desc-rw", "tx-regs-rw", "rx-desc-rw", "rx-regs-rw" };

static void line(const char *tag, int bad, const char *fmt, va_list ap)
{
	char b[640];
	vsnprintf(b, sizeof(b), fmt, ap);
	printf("%s %s\n", tag, b);
	if (bad)
		g_fail = 1;
}

static int __attribute__((format(printf, 2, 3))) check(int cond, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	line(cond ? "ok  " : "FAIL", !cond, fmt, ap);
	va_end(ap);
	return cond;
}

static void __attribute__((format(printf, 1, 2))) fail(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	line("FAIL", 1, fmt, ap);
	va_end(ap);
}

static void __attribute__((format(printf, 1, 2))) untested(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	line("UNTESTED", 0, fmt, ap);
	va_end(ap);
}

static int expect(const char *what, kern_return_t got, kern_return_t want)
{
	return check(got == want, "%s: 0x%x (%s)%s%s", what, (unsigned)got, rname(got), got == want ? "" : ", expected ",
		     got == want ? "" : rname(want));
}

static int verdict(const char *cmd)
{
	if (g_stop == 2)
		g_fail = 1;
	printf("%s %s\n", g_fail ? "FAIL" : "PASS", cmd);
	return g_fail ? 1 : 0;
}

/* ---- the registry ------------------------------------------------------------------------- */

static CFTypeRef prop(io_registry_entry_t e, const char *key)
{
	CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
	CFTypeRef v = k ? IORegistryEntryCreateCFProperty(e, k, kCFAllocatorDefault, 0) : NULL;
	if (k)
		CFRelease(k);
	return v;
}

static int prop_num(io_registry_entry_t e, const char *key, int64_t *out)
{
	CFTypeRef v = prop(e, key);
	int ok = 0;
	if (v && CFGetTypeID(v) == CFNumberGetTypeID())
		ok = CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, out) != 0;
	else if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) {
		*out = CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0;
		ok = 1;
	}
	if (v)
		CFRelease(v);
	return ok;
}

static int prop_str(io_registry_entry_t e, const char *key, char *out, size_t n)
{
	CFTypeRef v = prop(e, key);
	int ok = v && CFGetTypeID(v) == CFStringGetTypeID() &&
		 CFStringGetCString((CFStringRef)v, out, (CFIndex)n, kCFStringEncodingUTF8);
	if (v)
		CFRelease(v);
	if (!ok)
		snprintf(out, n, "-");
	return ok;
}

/* The domain UUID of this Mac's controller above a service: its local node is a child of the controller. */
static int local_uuid(io_service_t s, char *out, size_t n)
{
	io_registry_entry_t e = s, parent;
	int rc = -1;

	IOObjectRetain(e);
	for (int depth = 0; depth < 8 && rc; depth++) {
		if (IORegistryEntryGetParentEntry(e, kIOServicePlane, &parent) != KERN_SUCCESS)
			break;
		IOObjectRelease(e);
		e = parent;
		if (!IOObjectConformsTo(e, "IOThunderboltController"))
			continue;
		io_iterator_t it;
		io_registry_entry_t c;
		if (IORegistryEntryGetChildIterator(e, kIOServicePlane, &it) != KERN_SUCCESS)
			break;
		while ((c = IOIteratorNext(it))) {
			if (rc && IOObjectConformsTo(c, "IOThunderboltLocalNode"))
				rc = prop_str(c, "Domain UUID", out, n) ? 0 : -1;
			IOObjectRelease(c);
		}
		IOObjectRelease(it);
		break;
	}
	IOObjectRelease(e);
	return rc;
}

struct cable {
	io_service_t svc;       /* channel 0's service, retained */
	char key[84], local[40], remote[40];
	uint32_t end;           /* 1: this end has the lower UUID */
};

static int cable_cmp(const void *a, const void *b)
{
	return strcmp(((const struct cable *)a)->key, ((const struct cable *)b)->key);
}

/* Every cable whose channel 0 this extension serves, in the order both ends compute. Retained. */
static int scan(struct cable *c, int max)
{
	io_iterator_t it;
	io_service_t s;
	int n = 0;

	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(RTBM_CLASS_LANE0), &it) != KERN_SUCCESS)
		return 0;
	while ((s = IOIteratorNext(it))) {
		io_registry_entry_t xd = 0;
		int ok = 0;
		if (n < max && IORegistryEntryGetParentEntry(s, kIOServicePlane, &xd) == KERN_SUCCESS) {
			ok = prop_str(xd, "Domain UUID", c[n].remote, sizeof(c[n].remote)) &&
			     local_uuid(s, c[n].local, sizeof(c[n].local)) == 0 && strcmp(c[n].local, c[n].remote) != 0;
		}
		if (xd)
			IOObjectRelease(xd);
		if (!ok) {
			IOObjectRelease(s);
			continue;
		}
		int low = strcmp(c[n].local, c[n].remote) < 0;
		snprintf(c[n].key, sizeof(c[n].key), "%s|%s", low ? c[n].local : c[n].remote, low ? c[n].remote : c[n].local);
		c[n].end = low ? 1 : 2;
		c[n].svc = s;
		n++;
	}
	IOObjectRelease(it);
	qsort(c, (size_t)n, sizeof(*c), cable_cmp);
	return n;
}

/* The service of class `cls` beside `first` under the same link object, retained; 0 if none. */
static io_service_t sibling(io_service_t first, const char *cls)
{
	io_registry_entry_t xd = 0, c;
	io_iterator_t it = 0;
	io_service_t out = 0;

	if (IORegistryEntryGetParentEntry(first, kIOServicePlane, &xd) != KERN_SUCCESS)
		return 0;
	if (IORegistryEntryGetChildIterator(xd, kIOServicePlane, &it) == KERN_SUCCESS) {
		while ((c = IOIteratorNext(it))) {
			if (!out && IOObjectConformsTo(c, cls))
				out = c;
			else
				IOObjectRelease(c);
		}
		IOObjectRelease(it);
	}
	IOObjectRelease(xd);
	return out;
}

static io_service_t find_lane(int cable, int channel)
{
	struct cable c[MAX_CABLES];
	int n = scan(c, MAX_CABLES);
	io_service_t out = 0;

	for (int i = 0; i < n; i++) {
		if (i == cable && channel == 0) {
			out = c[i].svc;
			continue;
		}
		if (i == cable)
			out = sibling(c[i].svc, RTBM_CLASS_LANE1);
		IOObjectRelease(c[i].svc);
	}
	return out;
}

static void print_service(int cable, int channel, io_service_t s, const struct cable *c)
{
	int64_t abi = -1, ch = -1, st = -1, pend = -1, lp = -1, np = -1, route = -1, ceil = -1, router = -1, lim = -1, unt = -1;
	char ver[32];
	uint64_t id = 0;

	prop_num(s, RTBM_PROP_ABI, &abi);
	prop_str(s, RTBM_PROP_VERSION, ver, sizeof(ver));
	prop_num(s, RTBM_PROP_CHANNEL, &ch);
	prop_num(s, RTBM_PROP_STATE, &st);
	prop_num(s, RTBM_PROP_TX_PENDING, &pend);
	prop_num(s, RTBM_PROP_LANE_PORT, &lp);
	prop_num(s, RTBM_PROP_NHI_PORT, &np);
	prop_num(s, RTBM_PROP_ROUTE, &route);
	prop_num(s, RTBM_PROP_TRUST_MAX, &ceil);
	prop_num(s, RTBM_PROP_ROUTER, &router);
	prop_num(s, RTBM_PROP_REG_LIMIT_MB, &lim);
	prop_num(s, RTBM_PROP_UNTESTED, &unt);  /* the running system is not one the extension was tried on */
	IORegistryEntryGetRegistryEntryID(s, &id);
	printf("cable=%d channel=%d channel_prop=%lld abi=%lld version=%s state=%s state_n=%lld tx_pending=%lld lane_port=%lld "
	       "nhi_port=%lld route=0x%llx ceiling=%lld router=%lld reg_limit_mb=%lld end=%u peer=%s entry=0x%llx "
	       "untested=%lld\n",
	       cable, channel, (long long)ch, (long long)abi, ver, st < 0 ? "-" : stname((uint64_t)st), (long long)st,
	       (long long)pend, (long long)lp, (long long)np, (unsigned long long)route, (long long)ceil, (long long)router,
	       (long long)lim, c->end, c->remote, (unsigned long long)id, (long long)unt);
	if (unt == 1)
		printf("# cable=%d channel=%d: an untested system for this extension: please report the result (the Mac's model, "
		       "the macOS version and build, the extension's version, what ran)\n", cable, channel);
}

/* ---- one lane, through its user client ------------------------------------------------------ */

struct lane {
	io_service_t svc;
	io_connect_t conn;
	IONotificationPortRef note_port;
	io_object_t note;
	uint32_t mode, ring;
	struct rtbm_claim cl;
	struct rtbm_claim_out co;
	int claimed, handed;            /* handed: ring mode, the descriptors and index words are this process's */
	uint32_t maps;                  /* bit per RTBM_MEM_* type mapped */
	void *va[RTBM_MEM_TYPES];
	size_t len[RTBM_MEM_TYPES];
	const volatile struct rtbm_status *st;
	const volatile uint32_t *log;
	uint8_t *txb, *rxb;
	volatile struct desc *txd, *rxd;        /* read-only views until the hand-over, writable after */
	volatile uint8_t *txr, *rxr;            /* writable register pages, after UNLOCK REGS */
	uint64_t tx_dma, tx_end, rx_dma, rx_end;
	uint32_t tx_head, tx_tail, rx_head, rx_tail, rx_bell;
	uint64_t rx_read, tx_base;              /* kernel-mediated: log entries taken; tx_frames_done at the start */
	uint64_t sent, completed, got, probes, damaged;
	uint32_t slot, seq;
	int owe_reply, saw_clean;
	uint64_t next_probe;
};

static void on_interest(void *ctx, io_service_t s, uint32_t type, void *arg)
{
	(void)ctx;
	(void)s;
	(void)arg;
	if (type == kIOMessageServiceIsTerminated) {
		__atomic_store_n(&g_gone, 1, __ATOMIC_SEQ_CST);
		say("# the lane's service is terminated (the link went): no register access from here on\n");
	}
}

/* Find and open the service; `notify`: ask for the notice of its end (ring mode refuses to run without it, as the
 * library does). */
static int lane_open(struct lane *l, const struct opts *o, int notify)
{
	kern_return_t r;

	memset(l, 0, sizeof(*l));
	if (!(l->svc = find_lane(o->cable, o->channel))) {
		fail("no service of interface 4 for cable %d channel %d (rtbm_tool list shows them)", o->cable, o->channel);
		return -1;
	}
	if ((r = IOServiceOpen(l->svc, mach_task_self(), 0, &l->conn)) != KERN_SUCCESS) {
		l->conn = 0;
		fail("IOServiceOpen: 0x%x (%s)", (unsigned)r, rname(r));
		return -1;
	}
	if (notify) {
		l->note_port = IONotificationPortCreate(kIOMainPortDefault);
		if (l->note_port) {
			IONotificationPortSetDispatchQueue(l->note_port, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
			if (IOServiceAddInterestNotification(l->note_port, l->svc, kIOGeneralInterest, on_interest, NULL, &l->note) !=
			    KERN_SUCCESS)
				l->note = 0;
		}
		if (!l->note) {
			fail("no notice of the service's end can be had: ring mode refused");
			return -1;
		}
	}
	return 0;
}

static kern_return_t lane_info(struct lane *l, struct rtbm_info *inf)
{
	size_t sz = sizeof(*inf);
	kern_return_t r;

	memset(inf, 0, sizeof(*inf));
	r = IOConnectCallStructMethod(l->conn, RTBM_SEL_INFO, NULL, 0, inf, &sz);
	return r == KERN_SUCCESS && sz < sizeof(*inf) ? kIOReturnUnderrun : r;
}

static kern_return_t lane_check(struct lane *l, struct rtbm_check *ck)
{
	size_t sz = sizeof(*ck);
	kern_return_t r;

	memset(ck, 0, sizeof(*ck));
	r = IOConnectCallStructMethod(l->conn, RTBM_SEL_CHECK, NULL, 0, ck, &sz);
	return r == KERN_SUCCESS && sz < sizeof(*ck) ? kIOReturnUnderrun : r;
}

static kern_return_t lane_unlock(struct lane *l, uint64_t key, struct rtbm_unlock_out *u)
{
	size_t sz = sizeof(*u);
	kern_return_t r;

	memset(u, 0, sizeof(*u));
	r = IOConnectCallMethod(l->conn, RTBM_SEL_UNLOCK, &key, 1, NULL, 0, NULL, NULL, u, &sz);
	return r == KERN_SUCCESS && sz < sizeof(*u) ? kIOReturnUnderrun : r;
}

static kern_return_t lane_post(struct lane *l, uint32_t ring, const struct rtbm_post_entry *e, uint32_t n, uint32_t *state)
{
	struct rtbm_post p;
	uint64_t s = 0;
	uint32_t nout = 1;
	kern_return_t r;

	memset(&p, 0, sizeof(p));
	p.ring = ring;
	p.count = n;
	memcpy(p.e, e, (size_t)n * sizeof(*e));
	r = IOConnectCallMethod(l->conn, RTBM_SEL_POST, NULL, 0, &p, sizeof(p), &s, &nout, NULL, NULL);
	if (state)
		*state = nout ? (uint32_t)s : 0;
	return r;
}

/* The claim's geometry, the library's defaults: queue flags 8 and 8 in ring mode, the family's otherwise. */
static void geometry(struct rtbm_claim *cl, const struct opts *o, uint32_t mode, uint32_t ring)
{
	memset(cl, 0, sizeof(*cl));
	cl->mode = mode;
	cl->ring_size = ring;
	cl->e2e = o->e2e;
	cl->hop_out = cl->hop_in = o->hop;
	cl->tx_qflags = cl->rx_qflags = mode == RTBM_MODE_RING ? 8u : RTBM_UNSET32;
	cl->flags = o->eager ? RTBM_CLAIM_EAGER : 0;
	cl->tx_irq_mode = cl->tx_idx_mode = cl->rx_irq_mode = cl->rx_idx_mode = RTBM_UNSET32;
}

/* CLAIM; "busy" (a teardown under way) asked again every 2 ms for up to 5 s, as the library does. */
static kern_return_t lane_claim(struct lane *l, const struct rtbm_claim *cl)
{
	kern_return_t r;

	for (unsigned waited = 0;; waited += 2) {
		size_t sz = sizeof(l->co);
		memset(&l->co, 0, sizeof(l->co));
		r = IOConnectCallStructMethod(l->conn, RTBM_SEL_CLAIM, cl, sizeof(*cl), &l->co, &sz);
		if (r == KERN_SUCCESS && sz < sizeof(l->co))
			r = kIOReturnUnderrun;
		if (r != kIOReturnBusy || waited >= 5000 || g_stop)
			break;
		nap_us(2000);
	}
	if (r == kIOReturnNotPrivileged)
		printf("# ring mode needs the trust ceiling at %u in the extension's property list (\"%s\")\n", RTBM_TRUST_REGS,
		       RTBM_PROP_TRUST_MAX);
	if (r != KERN_SUCCESS)
		return r;
	l->claimed = 1;
	l->cl = *cl;
	l->mode = cl->mode;
	l->ring = l->co.ring_size;
	l->tx_head = l->tx_tail = l->co.tx_head;
	l->rx_tail = l->co.rx_tail;
	l->rx_head = l->rx_bell = l->co.rx_head;
	printf("# claimed: %s, state %s, wire hops %u out %u in, rings %u/%u, ring size %u, pending %u, trust ceiling %u, "
	       "indexes tx %u/%u rx %u/%u\n", l->co.result == RTBM_CLAIM_ADOPTED ? "adopted" : l->co.result == RTBM_CLAIM_FRESH ?
	       "fresh" : "no result", stname(l->co.state), l->co.hop_out, l->co.hop_in, l->co.tx_ring, l->co.rx_ring,
	       l->co.ring_size, l->co.tx_pending, l->co.trust_ceiling, l->co.tx_head, l->co.tx_tail, l->co.rx_head,
	       l->co.rx_tail);
	if (l->ring < RTBM_RING_MIN || (l->mode == RTBM_MODE_RING && (l->ring > RTBM_RING_MAX_RING || l->tx_head >= l->ring ||
	    l->rx_head >= l->ring || l->rx_tail >= l->ring)))
		return kIOReturnUnderrun;       /* said by the caller's check: an answer that cannot be used */
	return KERN_SUCCESS;
}

static void *lane_map(struct lane *l, uint32_t type, kern_return_t *rp)
{
	uint64_t in = type, o[2] = { 0, 0 };
	uint32_t n = 2;
	kern_return_t r = IOConnectCallScalarMethod(l->conn, RTBM_SEL_MAP, &in, 1, o, &n);

	if (r == KERN_SUCCESS && (n < 2 || !o[0]))
		r = kIOReturnUnderrun;
	if (rp)
		*rp = r;
	if (r != KERN_SUCCESS)
		return NULL;
	l->maps |= 1u << type;
	l->va[type] = (void *)(uintptr_t)o[0];
	l->len[type] = (size_t)o[1];
	return l->va[type];
}

static kern_return_t unmap_raw(struct lane *l, uint32_t type)
{
	uint64_t in = type;
	return IOConnectCallScalarMethod(l->conn, RTBM_SEL_UNMAP, &in, 1, NULL, NULL);
}

static kern_return_t lane_unmap(struct lane *l, uint32_t type)
{
	kern_return_t r = unmap_raw(l, type);
	if (r == KERN_SUCCESS || r == kIOReturnNotFound) {
		l->maps &= ~(1u << type);
		l->va[type] = NULL;
		l->len[type] = 0;
	}
	return r;
}

/* Every map of this lane removed, the register pages first (the library's order at its close). */
static void lane_unmap_all(struct lane *l)
{
	static const uint32_t order[] = { RTBM_MEM_TX_REGS_RW, RTBM_MEM_RX_REGS_RW, RTBM_MEM_TX_REGS, RTBM_MEM_RX_REGS,
					  RTBM_MEM_TX_DESC_RW, RTBM_MEM_RX_DESC_RW, RTBM_MEM_TX_DESC, RTBM_MEM_RX_DESC,
					  RTBM_MEM_TX, RTBM_MEM_RX, RTBM_MEM_STATUS };

	l->txr = l->rxr = NULL;
	l->txd = l->rxd = NULL;
	l->txb = l->rxb = NULL;
	l->st = NULL;
	l->log = NULL;
	for (unsigned i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
		if (!(l->maps & (1u << order[i])))
			continue;
		kern_return_t r = lane_unmap(l, order[i]);
		if (r != KERN_SUCCESS)
			printf("# UNMAP %s at the close: 0x%x (%s)\n", mem_name[order[i]], (unsigned)r, rname(r));
	}
}

static void lane_close(struct lane *l)
{
	if (l->conn)
		lane_unmap_all(l);
	if (l->note)
		IOObjectRelease(l->note);
	if (l->note_port)
		IONotificationPortDestroy(l->note_port);
	if (l->conn)
		IOServiceClose(l->conn);
	if (l->svc)
		IOObjectRelease(l->svc);
	l->note = 0;
	l->note_port = NULL;
	l->conn = 0;
	l->svc = 0;
}

static int map_must(struct lane *l, uint32_t type, void **out)
{
	kern_return_t r;
	size_t want = type == RTBM_MEM_TX ? RTBM_TX_BYTES : type == RTBM_MEM_RX ? RTBM_RX_BYTES :
		      type == RTBM_MEM_STATUS ? RTBM_STATUS_BYTES :
		      (type == RTBM_MEM_TX_REGS_RW || type == RTBM_MEM_RX_REGS_RW) ? RTBM_INDEX_OFFSET + 4u :
		      (size_t)l->ring * sizeof(struct desc);
	void *p = lane_map(l, type, &r);

	if (!p || l->len[type] < want) {
		fail("MAP %s: 0x%x (%s), %zu bytes for at least %zu", mem_name[type], (unsigned)r, rname(r), l->len[type], want);
		return -1;
	}
	*out = p;
	return 0;
}

/* The pages every command that moves frames needs: status page, both buffers, and in ring mode the read-only views
 * of both rings. Ring mode under --eager: the hand-over at once. */
static int lane_handover(struct lane *l);

static int lane_base_maps(struct lane *l)
{
	void *p;

	if (map_must(l, RTBM_MEM_STATUS, &p))
		return -1;
	l->st = p;
	l->log = (const volatile uint32_t *)((const volatile uint8_t *)p + RTBM_RX_LOG_OFFSET);
	if (!check(l->st->status_abi == RTBM_ABI && l->st->link_alive == 1, "status page: interface %u, link_alive %u",
		   l->st->status_abi, l->st->link_alive))
		return -1;
	if (map_must(l, RTBM_MEM_TX, &p))
		return -1;
	l->txb = p;
	if (map_must(l, RTBM_MEM_RX, &p))
		return -1;
	l->rxb = p;
	if (l->mode == RTBM_MODE_KMED) {
		l->rx_read = __atomic_load_n(&l->st->rx_frames, __ATOMIC_ACQUIRE);
		l->tx_base = __atomic_load_n(&l->st->tx_frames_done, __ATOMIC_ACQUIRE);
		return 0;
	}
	if (map_must(l, RTBM_MEM_TX_DESC, &p))
		return -1;
	l->txd = p;
	if (map_must(l, RTBM_MEM_RX_DESC, &p))
		return -1;
	l->rxd = p;
	if (l->cl.flags & RTBM_CLAIM_EAGER)
		return lane_handover(l);
	return 0;
}

/* One aligned 32-bit store of a whole index word, as the library makes it: after the fence, and only while the
 * link is up (the service's end not announced, link_alive still 1). */
static int idx_store(struct lane *l, int rx, uint32_t word)
{
	volatile uint8_t *reg = rx ? l->rxr : l->txr;

	fence();
	if (!reg || __atomic_load_n(&g_gone, __ATOMIC_SEQ_CST) || !l->st || !l->st->link_alive)
		return -1;
	*(volatile uint32_t *)(reg + RTBM_INDEX_OFFSET) = word;
	return 0;
}

static uint32_t ring_used(const struct lane *l)
{
	return (l->tx_head + l->ring - l->tx_tail) % l->ring;
}

static void reap(struct lane *l)
{
	if (l->mode == RTBM_MODE_KMED) {
		if (l->st)
			l->completed = __atomic_load_n(&l->st->tx_frames_done, __ATOMIC_ACQUIRE) - l->tx_base;
		return;
	}
	while (l->txd && l->tx_tail != l->tx_head && (l->txd[l->tx_tail].word & D_DONE)) {
		l->tx_tail = (l->tx_tail + 1) % l->ring;
		l->completed++;
	}
}

static uint32_t pending_kernel(struct lane *l)
{
	struct rtbm_info inf;
	return lane_info(l, &inf) == KERN_SUCCESS ? inf.tx_pending : 0xFFFFFFFFu;
}

/* Send `frames` frames of this tool (4 KiB each, the last `last` bytes): kernel-mediated by SEND, ring mode by POST
 * before the hand-over and by descriptors and one index store after it (the library's way). */
static kern_return_t send_frames(struct lane *l, uint32_t kind, uint32_t frames, uint32_t last)
{
	struct frame_head h = { FRAME_MAGIC, kind, 0, (uint32_t)getpid() };
	kern_return_t r;

	if (!frames || frames > RTBM_TX_SLOTS || !last || last > RTBM_FRAME)
		return kIOReturnBadArgument;
	if (__atomic_load_n(&g_gone, __ATOMIC_SEQ_CST))
		return kIOReturnNotAttached;
	if (l->mode == RTBM_MODE_KMED) {
		uint32_t s = l->slot + frames > RTBM_TX_SLOTS ? 0 : l->slot;
		for (uint32_t f = 0; f < frames; f++) {
			h.seq = l->seq + f;
			memcpy(l->txb + (size_t)(s + f) * RTBM_FRAME, &h, sizeof(h));
		}
		uint64_t in[2] = { (uint64_t)s * RTBM_FRAME, (uint64_t)(frames - 1) * RTBM_FRAME + last };
		r = IOConnectCallScalarMethod(l->conn, RTBM_SEL_SEND, in, 2, NULL, NULL);
		if (r == KERN_SUCCESS) {
			l->slot = (s + frames) % RTBM_TX_SLOTS;
			l->sent += frames;
			l->seq += frames;
		}
		return r;
	}
	if (ring_used(l) + frames > l->ring - 1) {
		reap(l);
		if (ring_used(l) + frames > l->ring - 1)
			return kIOReturnBusy;   /* this tool's own: the ring is full */
	}
	if (!l->handed) {
		struct rtbm_post_entry e[RTBM_POST_MAX];
		uint32_t state;
		if (frames > RTBM_POST_MAX)
			return kIOReturnBadArgument;
		for (uint32_t f = 0; f < frames; f++) {
			uint32_t pos = (l->tx_head + f) % l->ring, len = f + 1 == frames ? last : RTBM_FRAME;
			h.seq = l->seq + f;
			memcpy(l->txb + (size_t)pos * RTBM_FRAME, &h, sizeof(h));
			e[f].slot = pos;        /* transmit slot = descriptor index: unique while it is pending */
			e[f].word = (len & 0xFFFu) | D_EOF(f + 1 == frames ? 3 : 2) | D_SOF(1);
		}
		r = lane_post(l, RTBM_RING_TX, e, frames, &state);
		if (r == KERN_SUCCESS) {
			l->tx_head = (l->tx_head + frames) % l->ring;
			l->sent += frames;
			l->seq += frames;
		}
		return r;
	}
	for (uint32_t f = 0; f < frames; f++) {
		uint32_t pos = l->tx_head, len = f + 1 == frames ? last : RTBM_FRAME;
		uint64_t a = l->tx_dma + (uint64_t)pos * RTBM_FRAME;
		volatile struct desc *d = &l->txd[pos];
		if (a < l->tx_dma || a + RTBM_FRAME > l->tx_end)
			return kIOReturnBadArgument;    /* the trust boundary: never an address outside the buffer */
		h.seq = l->seq + f;
		memcpy(l->txb + (size_t)pos * RTBM_FRAME, &h, sizeof(h));
		d->addr = a;
		d->zero = 0;
		d->word = (len & 0xFFFu) | D_EOF(f + 1 == frames ? 3 : 2) | D_SOF(1) | D_POSTED;
		l->tx_head = (pos + 1) % l->ring;
	}
	l->sent += frames;
	l->seq += frames;
	return idx_store(l, 0, l->tx_head << 16) ? kIOReturnNotAttached : KERN_SUCCESS;
}

static void frame_in(struct lane *l, const uint8_t *d, uint32_t len, int bad)
{
	struct frame_head h;

	l->got++;
	if (bad) {
		l->damaged++;
		return;
	}
	l->saw_clean = 1;
	if (len >= sizeof(h)) {
		memcpy(&h, d, sizeof(h));
		if (h.magic == FRAME_MAGIC && h.kind == K_PROBE) {
			l->probes++;
			l->owe_reply = 1;
		}
	}
}

static unsigned rx_take_kmed(struct lane *l)
{
	uint64_t n = __atomic_load_n(&l->st->rx_frames, __ATOMIC_ACQUIRE);
	unsigned took = 0;

	if (n - l->rx_read > RTBM_RX_LOG)
		l->rx_read = n - RTBM_RX_LOG;   /* overtaken: the oldest entries are gone */
	for (; l->rx_read < n; l->rx_read++, took++) {
		uint32_t e = l->log[l->rx_read % RTBM_RX_LOG], slot = RTBM_LOG_SLOT(e);
		frame_in(l, l->rxb + (size_t)(slot % RTBM_RX_SLOTS) * RTBM_FRAME, RTBM_LOG_LEN(e),
			 (e & RTBM_LOG_ERROR) || slot >= RTBM_RX_SLOTS);
	}
	return took;
}

/* Ring mode before the hand-over: the descriptors given back since the last time, [rx_bell, rx_head), are written by
 * the kernel (POST, receive slot = descriptor index). 0 (some may be left on "busy"), or -1. */
static int give_back_quiet(struct lane *l)
{
	while (l->rx_bell != l->rx_head) {
		struct rtbm_post_entry e[RTBM_POST_MAX];
		uint32_t pos = l->rx_bell, n = 0, state;
		for (; pos != l->rx_head && n < RTBM_POST_MAX; pos = (pos + 1) % l->ring, n++) {
			e[n].slot = pos;
			e[n].word = 0;
		}
		kern_return_t r = lane_post(l, RTBM_RING_RX, e, n, &state);
		if (r == kIOReturnBusy)
			return 0;
		if (r != KERN_SUCCESS) {
			fail("POST of %u receive descriptors: 0x%x (%s)", n, (unsigned)r, rname(r));
			return -1;
		}
		l->rx_bell = pos;
	}
	return 0;
}

static unsigned rx_take_quiet(struct lane *l)
{
	unsigned took = 0;

	while (l->rx_tail != l->rx_bell) {      /* a frame can only be in a descriptor the controller was given */
		uint32_t w = l->rxd[l->rx_tail].word;
		if (!(w & D_DONE))
			break;
		frame_in(l, l->rxb + (size_t)l->rx_tail * RTBM_FRAME, D_LEN(w) ? D_LEN(w) : RTBM_FRAME,
			 (w & (D_CRC | D_POSTED)) != 0);
		l->rx_tail = (l->rx_tail + 1) % l->ring;
		l->rx_head = (l->rx_head + 1) % l->ring;
		took++;
	}
	if (l->rx_bell != l->rx_head)
		give_back_quiet(l);
	return took;
}

/* The descriptor at rx_head given back, pointing at its own receive slot (the trust boundary checked). */
static int rx_post_desc(struct lane *l)
{
	uint32_t pos = l->rx_head;
	uint64_t a = l->rx_dma + (uint64_t)pos * RTBM_FRAME;

	if (a < l->rx_dma || a + RTBM_FRAME > l->rx_end)
		return -1;
	l->rxd[pos].addr = a;
	l->rxd[pos].zero = 0;
	l->rxd[pos].word = D_POSTED;
	l->rx_head = (pos + 1) % l->ring;
	return 0;
}

static unsigned rx_take_handed(struct lane *l)
{
	unsigned took = 0;

	while (l->rx_tail != l->rx_head) {
		uint32_t w = l->rxd[l->rx_tail].word;
		if (!(w & D_DONE))
			break;
		frame_in(l, l->rxb + (size_t)l->rx_tail * RTBM_FRAME, D_LEN(w) ? D_LEN(w) : RTBM_FRAME,
			 (w & (D_CRC | D_POSTED)) != 0);
		l->rx_tail = (l->rx_tail + 1) % l->ring;
		if (rx_post_desc(l))
			break;
		took++;
	}
	if (l->rx_bell != l->rx_head && !idx_store(l, 1, l->rx_head))
		l->rx_bell = l->rx_head;
	return took;
}

/* Take what came in, give the descriptors back, count completions, answer a probe. */
static unsigned lane_poll(struct lane *l)
{
	unsigned n;

	if (!l->st)
		return 0;
	if (l->mode == RTBM_MODE_KMED)
		n = rx_take_kmed(l);
	else if (l->handed)
		n = rx_take_handed(l);
	else
		n = rx_take_quiet(l);
	reap(l);
	if (l->owe_reply && send_frames(l, K_REPLY, 1, PROBE_BYTES) == KERN_SUCCESS)
		l->owe_reply = 0;
	return n;
}

/* A probe every 50 ms; while nothing is heard the extension answers "busy" when one is outstanding (R1). */
static void probe_tick(struct lane *l)
{
	uint64_t t = now_ns();

	if (t < l->next_probe)
		return;
	l->next_probe = t + NS / 20;
	(void)send_frames(l, K_PROBE, 1, PROBE_BYTES);
}

/* 1: the extension says HEARD (CHECK promotes the lane when a clean frame is in); 0: not yet; -1: CHECK failed. */
static int lane_heard(struct lane *l)
{
	struct rtbm_check ck;
	kern_return_t r = lane_check(l, &ck);

	if (r != KERN_SUCCESS) {
		fail("CHECK while waiting to hear the peer: 0x%x (%s)", (unsigned)r, rname(r));
		return -1;
	}
	return ck.heard != 0 || ck.state == RTBM_ST_HEARD;
}

static int wait_heard(struct lane *l, unsigned seconds)
{
	uint64_t end = now_ns() + (uint64_t)seconds * NS, next = 0;

	while (!g_stop) {
		probe_tick(l);
		lane_poll(l);
		uint64_t t = now_ns();
		if (l->saw_clean || t >= next) {
			int h = lane_heard(l);
			if (h)
				return h > 0;
			l->saw_clean = 0;
			next = t + NS / 10;
		}
		if (t >= end)
			return 0;
		nap_us(1000);
	}
	return 0;
}

/* F2: the kernel's own 32-bit loads of both index words (CHECK) against what this tool, or the kernel for it, stored:
 * the software halves exactly; the controller's halves only as positions of the ring (the index may lag or lead the
 * done marks by a few descriptors). */
static void check_words(struct lane *l, const char *when)
{
	struct rtbm_check ck;
	kern_return_t r = lane_check(l, &ck);

	if (!expect("CHECK", r, KERN_SUCCESS))
		return;
	if (!check(ck.flags & RTBM_CHECK_WORDS, "CHECK %s loaded the index words (flags 0x%x)", when, ck.flags))
		return;
	uint32_t txsw = ck.tx_word >> 16, txc = ck.tx_word & 0xFFFFu, rxsw = ck.rx_word & 0xFFFFu, rxc = ck.rx_word >> 16;
	check(txsw == l->tx_head && rxsw == l->rx_bell, "F2 %s: software halves of the kernel's loads as stored (transmit "
	      "producer %u, this tool %u; receive consumer %u, this tool %u)", when, txsw, l->tx_head, rxsw, l->rx_bell);
	check(txc < l->ring && rxc < l->ring, "F2 %s: controller halves are ring positions (transmit consumer %u, receive "
	      "producer %u, ring %u)", when, txc, rxc, l->ring);
}

/* Ring mode, heard (or --eager): UNLOCK DESC, the kernel's indexes against this tool's, UNLOCK REGS, the writable maps;
 * from here on this process writes the descriptors and stores the index words, as the library does. */
static int lane_handover(struct lane *l)
{
	struct rtbm_unlock_out u;
	struct rtbm_check ck;
	kern_return_t r;
	void *p;

	for (int i = 0; i < 100 && l->rx_bell != l->rx_head; i++) {
		if (give_back_quiet(l) < 0)
			return -1;
		if (l->rx_bell != l->rx_head)
			nap_us(1000);
	}
	if (!check(l->rx_bell == l->rx_head, "every receive descriptor given back before the hand-over"))
		return -1;
	r = lane_unlock(l, RTBM_UNLOCK_DESC, &u);
	if (!expect("UNLOCK DESC once heard", r, KERN_SUCCESS))
		return -1;
	if (!check((u.unlock & RTBM_UNLOCKED_DESC) && u.tx_dma && u.rx_dma && u.tx_len >= RTBM_TX_BYTES &&
		   u.rx_len >= (uint64_t)RTBM_RX_SLOTS * RTBM_FRAME, "UNLOCK DESC answers levels 0x%x and the buffers' device "
		   "ranges (%llu and %llu bytes)", u.unlock, (unsigned long long)u.tx_len, (unsigned long long)u.rx_len))
		return -1;
	l->tx_dma = u.tx_dma;
	l->tx_end = u.tx_dma + u.tx_len;
	l->rx_dma = u.rx_dma;
	l->rx_end = u.rx_dma + u.rx_len;
	r = lane_check(l, &ck);
	if (!expect("CHECK before the hand-over", r, KERN_SUCCESS))
		return -1;
	if (!check(ck.tx_head == l->tx_head && ck.rx_head == l->rx_bell, "the kernel's indexes (transmit %u, receive %u) "
		   "are this tool's (%u, %u)", ck.tx_head, ck.rx_head, l->tx_head, l->rx_bell))
		return -1;
	if (ck.flags & RTBM_CHECK_WORDS)
		check((ck.tx_word >> 16) == l->tx_head && (ck.rx_word & 0xFFFFu) == l->rx_bell, "F2 before the hand-over: the "
		      "kernel's loads 0x%08x and 0x%08x hold the indexes it wrote", ck.tx_word, ck.rx_word);
	else
		fail("CHECK before the hand-over did not load the index words (flags 0x%x)", ck.flags);
	r = lane_unlock(l, RTBM_UNLOCK_REGS, &u);
	if (!expect("UNLOCK REGS", r, KERN_SUCCESS) ||
	    !check(u.unlock & RTBM_UNLOCKED_REGS, "UNLOCK REGS holds the level (0x%x)", u.unlock))
		return -1;
	if (map_must(l, RTBM_MEM_TX_DESC_RW, &p))
		return -1;
	l->txd = p;
	if (map_must(l, RTBM_MEM_RX_DESC_RW, &p))
		return -1;
	l->rxd = p;
	if (map_must(l, RTBM_MEM_TX_REGS_RW, &p))
		return -1;
	l->txr = p;
	if (map_must(l, RTBM_MEM_RX_REGS_RW, &p))
		return -1;
	l->rxr = p;
	lane_unmap(l, RTBM_MEM_TX_DESC);        /* the read-only views of the quiet stage */
	lane_unmap(l, RTBM_MEM_RX_DESC);
	l->handed = 1;
	if (l->co.rx_head == l->co.rx_tail && (l->cl.flags & RTBM_CLAIM_EAGER)) {
		/* the eager claim, and the kernel gave the receive ring nothing: this process posts it */
		for (uint32_t i = 0; i + 1 < l->ring; i++)
			if (rx_post_desc(l))
				return -1;
		if (idx_store(l, 1, l->rx_head))
			return -1;
		l->rx_bell = l->rx_head;
	}
	printf("# the rings are this process's from here on (indexes tx %u rx %u)\n", l->tx_head, l->rx_head);
	return 0;
}

/* ---- maps --------------------------------------------------------------------------------- */

/* 1: the type may be mapped at this level; else the code the header gives a refusal in *why. */
static int mem_allowed(uint32_t mode, uint32_t unlock, uint32_t t, kern_return_t *why)
{
	int ring = mode == RTBM_MODE_RING;

	*why = KERN_SUCCESS;
	switch (t) {
	case RTBM_MEM_TX:
	case RTBM_MEM_RX:
	case RTBM_MEM_STATUS:
	case RTBM_MEM_TX_DESC:
	case RTBM_MEM_RX_DESC:
		return 1;
	case RTBM_MEM_TX_REGS:
	case RTBM_MEM_RX_REGS:
		*why = kIOReturnUnsupported;
		return ring;
	case RTBM_MEM_TX_DESC_RW:
	case RTBM_MEM_RX_DESC_RW:
		*why = ring ? kIOReturnNotPermitted : kIOReturnUnsupported;
		return ring && (unlock & RTBM_UNLOCKED_DESC);
	case RTBM_MEM_TX_REGS_RW:
	case RTBM_MEM_RX_REGS_RW:
		*why = ring ? kIOReturnNotPermitted : kIOReturnUnsupported;
		return ring && (unlock & RTBM_UNLOCKED_REGS);
	default:
		*why = kIOReturnBadArgument;
		return 0;
	}
}

static size_t mem_min(const struct lane *l, uint32_t t)
{
	switch (t) {
	case RTBM_MEM_TX: return RTBM_TX_BYTES;
	case RTBM_MEM_RX: return RTBM_RX_BYTES;
	case RTBM_MEM_STATUS: return RTBM_STATUS_BYTES;
	case RTBM_MEM_TX_DESC:
	case RTBM_MEM_RX_DESC:
	case RTBM_MEM_TX_DESC_RW:
	case RTBM_MEM_RX_DESC_RW: return (size_t)l->ring * sizeof(struct desc);
	default: return RTBM_INDEX_OFFSET + 4u;
	}
}

/* Every type at the lane's present level; the second MAP; the system's own call; UNMAP of each, twice for one. Pages
 * are mapped and unmapped only: nothing is read from them except the status page. */
static void maps_pass(struct lane *l, const char *level)
{
	struct rtbm_info inf;
	kern_return_t r = lane_info(l, &inf), why, got;
	uint32_t unlock = r == KERN_SUCCESS ? inf.unlock : 0;
	mach_vm_address_t a = 0;
	mach_vm_size_t sz = 0;

	printf("# maps at the level %s (unlock levels 0x%x)\n", level, unlock);
	for (uint32_t t = 0; t < RTBM_MEM_TYPES; t++) {
		int want = mem_allowed(l->mode, unlock, t, &why);
		void *p = lane_map(l, t, &got);
		if (want) {
			check(p && l->len[t] >= mem_min(l, t), "MAP %s: 0x%x (%s), %zu bytes (at least %zu)", mem_name[t],
			      (unsigned)got, rname(got), l->len[t], mem_min(l, t));
		} else {
			check(!p, "MAP %s refused at this level: 0x%x (%s)%s%s", mem_name[t], (unsigned)got, rname(got),
			      got == why || !got ? "" : "; the header suggests ", got == why || !got ? "" : rname(why));
			if (p)
				lane_unmap(l, t);
		}
	}
	if (l->maps & (1u << RTBM_MEM_STATUS)) {
		const volatile struct rtbm_status *s = l->va[RTBM_MEM_STATUS];
		uint64_t in = RTBM_MEM_STATUS, out2[2] = { 0, 0 };
		uint32_t n = 2;
		check(s->status_abi == RTBM_ABI && s->link_alive == 1 && (s->state == RTBM_ST_QUIET || s->state == RTBM_ST_HEARD),
		      "status page: interface %u, link_alive %u, state %s, heard %u", s->status_abi, s->link_alive,
		      stname(s->state), s->heard);
		/* the raw call: an unexpected second mapping is left to the close, which removes every map of the owner */
		got = IOConnectCallScalarMethod(l->conn, RTBM_SEL_MAP, &in, 1, out2, &n);
		expect("a second MAP of the status page", got, kIOReturnExclusiveAccess);
	}
	r = IOConnectMapMemory64(l->conn, RTBM_MEM_STATUS, mach_task_self(), &a, &sz, kIOMapAnywhere | kIOMapReadOnly);
	check(r != KERN_SUCCESS, "the system's own mapping call refused: 0x%x (%s)", (unsigned)r, rname(r));
	if (r == KERN_SUCCESS)
		IOConnectUnmapMemory64(l->conn, RTBM_MEM_STATUS, mach_task_self(), a);
	for (uint32_t t = 0; t < RTBM_MEM_TYPES; t++) {
		if (!(l->maps & (1u << t)))
			continue;
		r = lane_unmap(l, t);
		check(r == KERN_SUCCESS, "UNMAP %s: 0x%x (%s)", mem_name[t], (unsigned)r, rname(r));
	}
	expect("a second UNMAP of the status page", unmap_raw(l, RTBM_MEM_STATUS), kIOReturnNotFound);
}

static int claim_or_fail(struct lane *l, const struct opts *o, uint32_t mode)
{
	struct rtbm_claim cl;

	geometry(&cl, o, mode, o->ring);
	return expect("CLAIM", lane_claim(l, &cl), KERN_SUCCESS) ? 0 : -1;
}

static int cmd_maps(const struct opts *o)
{
	struct lane l;

	if (lane_open(&l, o, o->mode == RTBM_MODE_RING) || claim_or_fail(&l, o, o->mode))
		goto out;
	maps_pass(&l, o->eager ? "of the eager claim" : "of the quiet stage");
	if (o->wait_peer && !g_fail) {
		if (lane_base_maps(&l))
			goto out;
		printf("WAITING for a peer, %u s\n", o->wait_peer);
		if (!check(wait_heard(&l, o->wait_peer), "the peer heard within %u s", o->wait_peer))
			goto out;
		if (l.mode == RTBM_MODE_RING && !l.handed && lane_handover(&l))
			goto out;
		lane_unmap_all(&l);
		maps_pass(&l, "once heard");
	}
out:
	lane_close(&l);
	return verdict("maps");
}

/* ---- quiet -------------------------------------------------------------------------------- */

static void wait_sent(struct lane *l, unsigned ms)
{
	uint64_t end = now_ns() + (uint64_t)ms * 1000000ull;

	while (l->sent != l->completed && now_ns() < end && !g_stop) {
		lane_poll(l);
		nap_us(500);
	}
}

static int cmd_quiet(const struct opts *o)
{
	struct lane l;
	struct rtbm_info inf;
	struct rtbm_unlock_out u;
	kern_return_t r;
	int ring = o->mode == RTBM_MODE_RING;
	const char *one = ring ? "POST of one transmit descriptor" : "SEND of one frame";
	uint32_t p1;

	if (lane_open(&l, o, ring) || claim_or_fail(&l, o, o->mode))
		goto out;
	if (!check(l.co.result == RTBM_CLAIM_FRESH, "a fresh lane (result %u; an adopted one was left parked: start its peer to "
		   "release it first)", l.co.result))
		goto out;
	check(l.co.state == RTBM_ST_QUIET, "state after the claim: %s", stname(l.co.state));
	if (lane_base_maps(&l))
		goto out;
	check(l.st->state == RTBM_ST_QUIET && !l.st->heard, "status page: state %s, heard %u", stname(l.st->state),
	      l.st->heard);
	if (ring) {
		r = lane_info(&l, &inf);
		check(r == KERN_SUCCESS && (inf.flags & RTBM_INFO_KVIEW), "F1: the kernel holds its own view of the rings "
		      "(INFO 0x%x, flags 0x%x)", (unsigned)r, inf.flags);
		expect("UNLOCK DESC before anything was heard", lane_unlock(&l, RTBM_UNLOCK_DESC, &u), kIOReturnNotResponding);
	}
	expect(one, send_frames(&l, K_PROBE, 1, PROBE_BYTES), KERN_SUCCESS);
	p1 = pending_kernel(&l);
	r = send_frames(&l, K_PROBE, 1, PROBE_BYTES);
	if (r == kIOReturnBusy)
		check(1, "a second %s while the first is outstanding: busy (R1)", one);
	else if (r == KERN_SUCCESS && p1 == 0)
		untested("R1's busy: the first frame had left before the second was asked (pending 0): frames toward an end "
			 "with no lane are not held here (F4)");
	else
		fail("a second %s while quiet: 0x%x (%s), the first still pending (%u)", one, (unsigned)r, rname(r), p1);
	if (!ring) {
		r = send_frames(&l, K_DATA, 3, RTBM_FRAME);
		check(r == kIOReturnBusy || r == kIOReturnNotResponding, "a burst of 3 frames while quiet refused: 0x%x (%s)",
		      (unsigned)r, rname(r));
	}
	nap_us(100000);
	reap(&l);
	printf("# F4: 100 ms later the kernel counts %u transmit frames pending toward an end with no peer process (this "
	       "tool: %llu sent, %llu completed)\n", pending_kernel(&l), (unsigned long long)l.sent,
	       (unsigned long long)l.completed);
	r = lane_info(&l, &inf);
	check(r == KERN_SUCCESS && inf.state == RTBM_ST_QUIET && !inf.heard, "still quiet: state %s, heard %u",
	      stname(inf.state), inf.heard);
	if (!o->wait_peer || g_fail)
		goto out;
	printf("WAITING for a peer, %u s\n", o->wait_peer);
	if (!check(wait_heard(&l, o->wait_peer), "heard the peer within %u s", o->wait_peer))
		goto out;
	printf("HEARD\n");
	if (!ring) {
		uint64_t t0 = now_ns();
		while ((r = send_frames(&l, K_DATA, 3, RTBM_FRAME)) == kIOReturnBusy && now_ns() - t0 < 2 * NS && !g_stop) {
			lane_poll(&l);
			nap_us(1000);
		}
		expect("a burst of 3 frames once heard (R1 lifted)", r, KERN_SUCCESS);
	} else {
		if (lane_handover(&l))
			goto out;
		expect("3 frames written by this process once the rings were handed over",
		       send_frames(&l, K_DATA, 3, RTBM_FRAME), KERN_SUCCESS);
	}
	wait_sent(&l, 2000);
	check(l.sent == l.completed, "every frame sent left (%llu sent, %llu completed; the kernel counts %u pending)",
	      (unsigned long long)l.sent, (unsigned long long)l.completed, pending_kernel(&l));
	if (ring)
		check_words(&l, "after this process's stores");
	check(!l.damaged, "frames received %llu, damaged %llu", (unsigned long long)l.got, (unsigned long long)l.damaged);
out:
	lane_close(&l);
	return verdict("quiet");
}

/* ---- revoke ------------------------------------------------------------------------------- */

/* One child: heard, unlocked, the transmit register page mapped; REVOKE_REGS; then the store (`store`), or the
 * library's test of link_alive and no store. */
static int cmd_revoke_child(const struct opts *o, int store)
{
	struct lane l;
	kern_return_t r;
	uint32_t alive, word;
	volatile uint8_t *reg;

	printf("# child %d (pid %d): %s\n", store ? 1 : 2, (int)getpid(),
	       store ? "one store into the removed page; a bad-address signal is expected" :
	       "the library's test of link_alive, and no store");
	if (lane_open(&l, o, 1) || claim_or_fail(&l, o, RTBM_MODE_RING) || lane_base_maps(&l))
		goto out;
	if (!check(wait_heard(&l, o->wait_peer), "heard the peer within %u s", o->wait_peer) ||
	    (!l.handed && lane_handover(&l)))
		goto out;
	reg = l.txr;
	word = l.tx_head << 16;         /* the producer as it stands: the store gives the controller nothing new */
	printf("# asking REVOKE_REGS (transmit register page mapped, %zu bytes, link_alive %u)\n",
	       l.len[RTBM_MEM_TX_REGS_RW], l.st->link_alive);
	fflush(stdout);
	/* nothing between the call and the store allocates: the hole it leaves must stay a hole */
	r = IOConnectCallScalarMethod(l.conn, RTBM_SEL_REVOKE_REGS, NULL, 0, NULL, NULL);
	alive = l.st->link_alive;
	if (store) {
		if (r != KERN_SUCCESS) {
			fail("REVOKE_REGS: 0x%x (%s): no store made", (unsigned)r, rname(r));
			lane_close(&l);
			return 4;
		}
		fence();
		*(volatile uint32_t *)(reg + RTBM_INDEX_OFFSET) = word;
		fail("the store returned: the page was still mapped (REVOKE_REGS success, link_alive then %u)", alive);
		lane_close(&l);
		return 3;
	}
	expect("REVOKE_REGS", r, KERN_SUCCESS);
	if (!check(alive == 0, "link_alive reads %u after REVOKE_REGS: the library makes no store", alive))
		goto out;
	l.txr = l.rxr = NULL;
	{
		struct rtbm_unlock_out u;
		struct rtbm_info inf;
		expect("UNLOCK DESC after REVOKE_REGS", lane_unlock(&l, RTBM_UNLOCK_DESC, &u), kIOReturnOffline);
		expect("REVOKE_REGS again", IOConnectCallScalarMethod(l.conn, RTBM_SEL_REVOKE_REGS, NULL, 0, NULL, NULL),
		       KERN_SUCCESS);
		r = lane_info(&l, &inf);
		check(r == KERN_SUCCESS && (inf.flags & RTBM_INFO_REGS_REVOKED) && l.st->regs_revoked == 1, "INFO flags 0x%x and "
		      "the status page (regs_revoked %u) say the register pages were removed", inf.flags, l.st->regs_revoked);
		r = lane_unmap(&l, RTBM_MEM_TX_REGS_RW);
		printf("# UNMAP of the removed transmit register page: 0x%x (%s)\n", (unsigned)r, rname(r));
		r = lane_unmap(&l, RTBM_MEM_RX_REGS_RW);
		printf("# UNMAP of the removed receive register page: 0x%x (%s)\n", (unsigned)r, rname(r));
	}
out:
	lane_close(&l);
	return verdict(store ? "revoke child 1" : "revoke child 2");
}

/* posix_spawn of this program with `sub` in place of the command: a fresh process (no IOKit state inherited) */
static int run_child(int argc, char **argv, const char *sub, unsigned limit, int *status)
{
	char path[4096];
	uint32_t psz = sizeof(path);
	char *av[64];
	pid_t pid;

	if (_NSGetExecutablePath(path, &psz) != 0 || argc >= 63) {
		fail("this program's own path could not be had: no child started");
		return -1;
	}
	av[0] = path;
	av[1] = (char *)sub;
	for (int i = 2; i < argc; i++)
		av[i] = argv[i];
	av[argc] = NULL;
	fflush(stdout);
	if (posix_spawn(&pid, path, NULL, NULL, av, environ) != 0) {
		fail("posix_spawn of %s failed: no child started", sub);
		return -1;
	}
	for (uint64_t end = now_ns() + (uint64_t)limit * NS;;) {
		pid_t w = waitpid(pid, status, WNOHANG);
		if (w == pid)
			return 0;
		if (w < 0) {
			fail("waitpid of child %d failed", (int)pid);
			return -1;
		}
		if (now_ns() > end) {
			fail("child %d has not ended after %u s: it is not signalled from here (its own limit ends it)", (int)pid,
			     limit);
			return 1;
		}
		nap_us(10000);
	}
}

static int cmd_revoke(int argc, char **argv, const struct opts *o)
{
	int st = 0;
	unsigned lim = o->wait_peer + 50;
	io_service_t s;
	int64_t state = -1, pend = -1;

	printf("# revoke needs a peer at the other end of cable %d, on the same wire hop, started by the caller\n", o->cable);
	if (run_child(argc, argv, "_revoke-store", lim, &st))
		return verdict("revoke");
	if (WIFSIGNALED(st) && (WTERMSIG(st) == SIGBUS || WTERMSIG(st) == SIGSEGV))
		check(1, "child 1 ended by %s at its store into the removed page (F3; a crash report of rtbm_tool is expected)",
		      WTERMSIG(st) == SIGBUS ? "SIGBUS" : "SIGSEGV");
	else if (WIFSIGNALED(st))
		fail("child 1 ended by signal %d, not a bad-address signal", WTERMSIG(st));
	else
		fail("child 1 exited with status %d (3: its store did not fault; 4: REVOKE_REGS refused; 1: set-up failed)",
		     WEXITSTATUS(st));
	nap_us(300000);
	if (run_child(argc, argv, "_revoke-test", lim, &st))
		return verdict("revoke");
	check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child 2 ended with status %d (signal %d)", WIFEXITED(st) ?
	      WEXITSTATUS(st) : -1, WIFSIGNALED(st) ? WTERMSIG(st) : 0);
	nap_us(500000);
	if ((s = find_lane(o->cable, o->channel))) {
		prop_num(s, RTBM_PROP_STATE, &state);
		prop_num(s, RTBM_PROP_TX_PENDING, &pend);
		IOObjectRelease(s);
	}
	check(s && state >= 0 && state != RTBM_ST_LEAKED && state != RTBM_ST_SETUP && state != RTBM_ST_RINGS &&
	      state != RTBM_ST_QUIET && state != RTBM_ST_HEARD, "the lane after both children, from the registry: state %s, "
	      "transmit pending %lld (no owner left)", state < 0 ? "-" : stname((uint64_t)state), (long long)pend);
	return verdict("revoke");
}

/* ---- hold, sink, adopt, teardown ------------------------------------------------------------ */

/* the status page's probe: where the family ran the extension's receive completions */
static void probe_line(const struct lane *l)
{
	const volatile struct rtbm_status *st = l->st;

	if (!st || l->mode != RTBM_MODE_KMED)
		return;
	if (st->probe != RTBM_PROBE_CLAIMS) {
		printf("# probe: not written (probe word %u)\n", st->probe);
		return;
	}
	/* written at the end of each claim's posting burst and at each claim, not per completion */
	printf("# probe (as of the last claim): receive completions %u; during the claims' posting bursts: inside the "
	       "extension's own submit %u (deepest %u), while a claim posted %u, without the service's gate %u, off its "
	       "work loop %u\n", st->rx_cb_all, st->rx_cb_in_submit, st->rx_cb_depth_max, st->rx_cb_posting,
	       st->rx_cb_ungated, st->rx_cb_off_loop);
}

static int cmd_hold(const struct opts *o)
{
	struct lane l;
	kern_return_t r = KERN_SUCCESS;
	int heard = 0, ring = o->mode == RTBM_MODE_RING;
	uint32_t queued = 0;
	uint64_t end = 0;
	struct stat sb;

	if (lane_open(&l, o, ring) || claim_or_fail(&l, o, o->mode) || lane_base_maps(&l))
		goto out;
	heard = (l.cl.flags & RTBM_CLAIM_EAGER) || wait_heard(&l, o->hear);
	if (heard)
		printf("HEARD\n");
	else
		printf("QUIET: nothing heard within %u s\n", o->hear);
	if (heard && ring && !l.handed && lane_handover(&l))
		goto out;
	if (o->go) {
		printf("WAITING for %s\n", o->go);
		while (!g_stop && stat(o->go, &sb) != 0) {
			lane_poll(&l);
			nap_us(5000);
		}
	}
	if (g_stop)
		goto done;
	if (o->seconds)
		end = now_ns() + (uint64_t)o->seconds * NS;
	if (!o->stream) {
		uint32_t n = heard ? o->frames : 1;
		uint64_t t0 = now_ns();
		reap(&l);
		if (ring && n > l.ring - 1 - ring_used(&l))
			n = l.ring - 1 - ring_used(&l);
		if (n > (ring && !l.handed ? RTBM_POST_MAX : RTBM_TX_SLOTS))
			n = ring && !l.handed ? RTBM_POST_MAX : RTBM_TX_SLOTS;
		while (n && (r = send_frames(&l, K_DATA, n, RTBM_FRAME)) == kIOReturnBusy && heard && now_ns() - t0 < NS &&
		       !g_stop) {
			lane_poll(&l);
			nap_us(1000);
		}
		if (n && r == KERN_SUCCESS)
			queued = n;
		else if (n && !(r == kIOReturnBusy && !heard))
			fail("queuing %u frames: 0x%x (%s)", n, (unsigned)r, rname(r));
		/* quiet and busy: the probe is the one frame R1 allows; it stays the pending one */
		printf("READY pid=%d mode=%s %s queued=%u pending_tool=%llu pending_kernel=%u\n", (int)getpid(),
		       ring ? "ring" : "kmed", heard ? "heard" : "quiet", queued, (unsigned long long)(l.sent - l.completed),
		       pending_kernel(&l));
	} else {
		printf("READY pid=%d mode=%s %s streaming\n", (int)getpid(), ring ? "ring" : "kmed", heard ? "heard" : "quiet");
	}
	while (!g_stop && (!end || now_ns() < end)) {
		if (o->stream && heard) {
			r = send_frames(&l, K_DATA, 8, RTBM_FRAME);
			if (r != KERN_SUCCESS && r != kIOReturnBusy) {
				fail("streaming: 0x%x (%s)", (unsigned)r, rname(r));
				break;
			}
		}
		lane_poll(&l);
		nap_us(o->stream ? 50 : 1000);
	}
done:
	printf("# hold ends (%s): sent %llu, completed %llu, received %llu (damaged %llu); the kernel counts %u pending\n",
	       g_stop == 1 ? "signal" : g_stop == 2 ? "limit" : "seconds", (unsigned long long)l.sent,
	       (unsigned long long)l.completed, (unsigned long long)l.got, (unsigned long long)l.damaged,
	       l.conn ? pending_kernel(&l) : 0);
	probe_line(&l);
out:
	lane_close(&l);
	return verdict("hold");
}

static int cmd_sink(const struct opts *o)
{
	struct lane l;
	unsigned secs = o->seconds ? o->seconds : 30;
	uint64_t t0, end, next = 0;
	int heard = 0;

	if (lane_open(&l, o, o->mode == RTBM_MODE_RING) || claim_or_fail(&l, o, o->mode) || lane_base_maps(&l))
		goto out;
	heard = (l.cl.flags & RTBM_CLAIM_EAGER) != 0;
	t0 = now_ns();
	end = t0 + (uint64_t)secs * NS;
	printf("SINK for %u s\n", secs);
	while (!g_stop && now_ns() < end) {
		if (!heard)
			probe_tick(&l);
		lane_poll(&l);
		uint64_t t = now_ns();
		if (!heard && (l.saw_clean || t >= next)) {
			int h = lane_heard(&l);
			if (h < 0)
				break;
			if (h) {
				heard = 1;
				printf("HEARD after %.1f s\n", (double)(t - t0) / 1e9);
				if (l.mode == RTBM_MODE_RING && !l.handed && lane_handover(&l))
					break;
			}
			l.saw_clean = 0;
			next = t + NS / 10;
		}
		nap_us(500);
	}
	printf("# sink: received %llu frames (probes %llu, damaged %llu), sent %llu, completed %llu\n",
	       (unsigned long long)l.got, (unsigned long long)l.probes, (unsigned long long)l.damaged,
	       (unsigned long long)l.sent, (unsigned long long)l.completed);
	check(heard, "the other end was heard");
	check(!l.damaged, "no damaged frame");
	probe_line(&l);
out:
	lane_close(&l);
	return verdict("sink");
}

static int cmd_adopt(const struct opts *o)
{
	struct lane l;
	struct rtbm_claim cl;
	struct rtbm_info inf;
	kern_return_t r;
	uint32_t ring = o->ring, left;
	unsigned waited = 0;

	if (lane_open(&l, o, 0))
		goto out;
	if (o->other)
		ring = o->ring / 2 >= RTBM_RING_MIN ? o->ring / 2 : o->ring * 2;
	geometry(&cl, o, o->mode, ring);
	r = lane_claim(&l, &cl);
	if (o->other) {
		check(r == kIOReturnExclusiveAccess, "a claim of another geometry (ring %u for %u) while parked: 0x%x (%s)%s",
		      ring, o->ring, (unsigned)r, rname(r), r == KERN_SUCCESS ? ": the lane was not parked, or the rule does "
		      "not hold (released again)" : "");
		goto out;
	}
	if (!expect("CLAIM of the same geometry", r, KERN_SUCCESS) ||
	    !check(l.co.result == RTBM_CLAIM_ADOPTED, "adopted (result %u: 1 fresh, 2 adopted)", l.co.result))
		goto out;
	printf("ADOPTED pending=%u state=%s\n", l.co.tx_pending, stname(l.co.state));
	check(l.co.state == RTBM_ST_QUIET, "the adopter starts at the quiet stage (%s)", stname(l.co.state));
	for (left = l.co.tx_pending; left && waited < o->wait_ms && !g_stop; waited += 2) {
		nap_us(2000);
		if ((r = lane_info(&l, &inf)) != KERN_SUCCESS) {
			fail("INFO while waiting for the previous owner's frames: 0x%x (%s)", (unsigned)r, rname(r));
			goto out;
		}
		left = inf.tx_pending;
	}
	if (!left)
		printf("DRAINED after %u ms\n", waited);
	check(!left, "the previous owner's %u frames left (%u still pending after %u ms; the library gives up at %u ms)",
	      l.co.tx_pending, left, waited, o->wait_ms);
out:
	lane_close(&l);
	return verdict("adopt");
}

static int cmd_teardown(const struct opts *o)
{
	struct lane l;
	uint64_t out = 0;
	uint32_t n = 1;

	if (geteuid() != 0) {
		printf("teardown is an administrator's command: run it as root (no test of this tool does)\n");
		return 2;
	}
	if (!lane_open(&l, o, 0)) {
		kern_return_t r = IOConnectCallScalarMethod(l.conn, RTBM_SEL_TEARDOWN, NULL, 0, &out, &n);
		if (expect("TEARDOWN", r, KERN_SUCCESS))
			printf("# transmit frames pending when it was done: %llu\n", (unsigned long long)out);
	}
	lane_close(&l);
	return verdict("teardown");
}

/* ---- list, info ---------------------------------------------------------------------------- */

static int cmd_list(void)
{
	struct cable c[MAX_CABLES];
	int n = scan(c, MAX_CABLES), total = 0, listed = 0;
	io_iterator_t it;
	io_service_t s;

	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(RTBM_CLASS_LANE), &it) == KERN_SUCCESS) {
		while ((s = IOIteratorNext(it))) {
			total++;
			IOObjectRelease(s);
		}
		IOObjectRelease(it);
	}
	for (int i = 0; i < n; i++) {
		io_service_t second = sibling(c[i].svc, RTBM_CLASS_LANE1);
		print_service(i, 0, c[i].svc, &c[i]);
		listed++;
		if (second) {
			print_service(i, 1, second, &c[i]);
			listed++;
			IOObjectRelease(second);
		} else {
			printf("cable=%d channel=1 absent\n", i);
		}
		IOObjectRelease(c[i].svc);
	}
	if (total > listed)
		printf("# %d services of the extension are not placed on a cable (a domain UUID could not be read)\n",
		       total - listed);
	if (!total)
		printf("# no service of interface 4 in the registry (class %s)\n", RTBM_CLASS_LANE);
	return total ? 0 : 1;
}

static const char *reason_name(uint32_t r)
{
	static const char *const n[] = { "-", "release", "peer", "host", "forced" };
	return r < sizeof(n) / sizeof(n[0]) ? n[r] : "unknown";
}

static int cmd_info(const struct opts *o)
{
	struct lane l;
	struct rtbm_info i;

	if (!lane_open(&l, o, 0) && expect("INFO", lane_info(&l, &i), KERN_SUCCESS)) {
#define P(f) printf("%-18s %u\n", #f, (unsigned)i.f)
		printf("%-18s 0x%llx\n", "route_string", (unsigned long long)i.route_string);
		P(lane_port_number); P(nhi_port_number); P(nhi_max_credits); P(lane_link_speed); P(lane_link_width);
		P(max_hop_id);
		printf("%-18s 0x%x\n", "router_tb_version", i.router_tb_version);
		printf("%-18s %u (%s)\n", "state", i.state, stname(i.state));
		P(abi); P(rx_slots); P(tx_cmds); P(ring_size); P(tx_ring_hop); P(rx_ring_hop); P(tx_wire_hop); P(peer_wire_hop);
		P(mode); P(channel);
		printf("%-18s 0x%x%s%s%s%s%s%s%s%s%s\n", "flags", i.flags, i.flags & RTBM_INFO_KVIEW ? " kview" : "",
		       i.flags & RTBM_INFO_LINK_ALIVE ? " link-alive" : "", i.flags & RTBM_INFO_OWNER_SELF ? " owner-self" : "",
		       i.flags & RTBM_INFO_OWNER_OTHER ? " owner-other" : "", i.flags & RTBM_INFO_STOPPING ? " stopping" : "",
		       i.flags & RTBM_INFO_REGS_REVOKED ? " regs-revoked" : "", i.flags & RTBM_INFO_PATHS_FIRST ? " paths-first" : "",
		       i.flags & RTBM_INFO_RX_SHORT ? " rx-short" : "", i.flags & RTBM_INFO_UNTESTED_SYSTEM ? " untested-system" : "");
		P(trust_ceiling); P(router_access); P(unlock); P(heard); P(tx_pending); P(rx_pending);
		printf("%-18s %u (%s)\n", "reason", i.reason, reason_name(i.reason));
		P(adoptions); P(claim_flags); P(e2e);
		printf("%-18s 0x%x\n%-18s 0x%x\n%-18s 0x%08x\n%-18s 0x%08x\n%-18s 0x%08x\n", "tx_qflags", i.tx_qflags, "rx_qflags",
		       i.rx_qflags, "tx_ctrl", i.tx_ctrl, "rx_ctrl", i.rx_ctrl, "rx_masks", i.rx_masks);
		P(reg_bytes_mb); P(reg_limit_mb);
#undef P
		check(i.abi == RTBM_ABI, "interface %u (this tool's: %u)", i.abi, RTBM_ABI);
	}
	lane_close(&l);
	return verdict("info");
}

/* ---- arguments ----------------------------------------------------------------------------- */

static int usage(void)
{
	fprintf(stderr,
		"usage: rtbm_tool list                                         (registry: state current, tx_pending at the "
		"last update, not live)\n"
		"       rtbm_tool info <cable> [ch]\n"
		"       rtbm_tool maps <cable> [ch] kmed|ring [--wait-peer S]\n"
		"       rtbm_tool quiet <cable> [ch] kmed|ring [--wait-peer S]\n"
		"       rtbm_tool revoke <cable> [ch] [--wait-peer S]          (ring mode; a peer must be there)\n"
		"       rtbm_tool hold <cable> [ch] kmed|ring [--frames N] [--stream] [--hear S] [--go FILE] [--seconds S]\n"
		"       rtbm_tool sink <cable> [ch] kmed|ring [--seconds S]\n"
		"       rtbm_tool adopt <cable> [ch] kmed|ring [--other-geometry] [--wait-ms N]\n"
		"       rtbm_tool teardown <cable> [ch]                        (root only; never called by the ladder)\n"
		"       rtbm_tool router ports <cable>                         (router: root, and router access in the property list)\n"
		"       rtbm_tool router read <cable> <route> <adapter> <space> <dword> [count]\n"
		"       rtbm_tool router write <cable> <route> <adapter> <space> <dword> <value> --yes\n"
		"       rtbm_tool router pulse <cable> <route> <adapter> <dword> <bit> <ms> [--relink S] [--yes]\n"
		"options of the commands that claim: --hop N --ring N --e2e N --eager --limit S (see the head of rtbm_tool.c)\n"
		"router: route 0 only (the router at the cable); space 0 hops, 1 adapter, 2 router, 3 counters; pulse: the\n"
		"  adapter space, <ms> 1..1000; without --yes only the downstream port reset of the cable's lane adapter\n");
	return 2;
}

static int num(const char *s, unsigned *out)
{
	char *end;
	unsigned long v = strtoul(s, &end, 0);

	if (!*s || *end || v > 0xFFFFFFFFul)
		return -1;
	*out = (unsigned)v;
	return 0;
}

static int parse(int argc, char **argv, struct opts *o)
{
	int have_cable = 0, have_channel = 0;
	unsigned v;

	memset(o, 0, sizeof(*o));
	o->cable = -1;
	o->ring = RTBM_RING_DEFAULT;
	o->e2e = 3;
	o->frames = 8;
	o->hear = 5;
	o->wait_ms = 5000;
	for (int i = 2; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--eager")) {
			o->eager = 1;
		} else if (!strcmp(a, "--stream")) {
			o->stream = 1;
		} else if (!strcmp(a, "--other-geometry")) {
			o->other = 1;
		} else if (!strcmp(a, "--go") && i + 1 < argc) {
			o->go = argv[++i];
		} else if (!strncmp(a, "--", 2)) {
			if (i + 1 >= argc || num(argv[i + 1], &v))
				return -1;
			i++;
			if (!strcmp(a, "--hop")) o->hop = v;
			else if (!strcmp(a, "--ring")) o->ring = v;
			else if (!strcmp(a, "--e2e")) o->e2e = v & 3u;
			else if (!strcmp(a, "--limit")) o->limit = v;
			else if (!strcmp(a, "--wait-peer")) o->wait_peer = v;
			else if (!strcmp(a, "--frames")) o->frames = v;
			else if (!strcmp(a, "--seconds")) o->seconds = v;
			else if (!strcmp(a, "--hear")) o->hear = v;
			else if (!strcmp(a, "--wait-ms")) o->wait_ms = v;
			else return -1;
		} else if (!strcmp(a, "kmed") && !o->mode) {
			o->mode = RTBM_MODE_KMED;
		} else if (!strcmp(a, "ring") && !o->mode) {
			o->mode = RTBM_MODE_RING;
		} else if (!have_cable && !num(a, &v) && v < MAX_CABLES) {
			o->cable = (int)v;
			have_cable = 1;
		} else if (have_cable && !have_channel && !o->mode && (!strcmp(a, "0") || !strcmp(a, "1"))) {
			o->channel = a[0] - '0';
			have_channel = 1;
		} else {
			return -1;
		}
	}
	if (o->ring < RTBM_RING_MIN || o->ring > RTBM_RING_MAX_KMED || (o->mode == RTBM_MODE_RING && o->ring > RTBM_RING_MAX_RING))
		return -1;
	return 0;
}

static unsigned default_limit(const char *cmd, const struct opts *o)
{
	if (!strcmp(cmd, "hold"))
		return o->seconds ? o->seconds + o->hear + 60 : 600;
	if (!strcmp(cmd, "sink"))
		return (o->seconds ? o->seconds : 30) + 30;
	if (!strcmp(cmd, "revoke"))
		return 2 * (o->wait_peer + 60);
	if (!strcmp(cmd, "adopt"))
		return o->wait_ms / 1000 + 30;
	if (!strcmp(cmd, "maps") || !strcmp(cmd, "quiet") || !strncmp(cmd, "_revoke", 7))
		return o->wait_peer + 40;
	return 20;
}

/* SIGTERM and SIGINT end a command in order; SIGALRM after `limit` seconds is the command's own bound. */
static void signals(unsigned limit)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGALRM, &sa, NULL);
	alarm(limit);
}

/* ---- router: the local router at a cable (selectors 13 to 15, behind UNLOCK ROUTER) ---------------- */

/* The adapter configuration space (USB4): ADP_CS_1 (dword 1) bits 7:0 point at the first capability; each
 * capability's first dword holds the next pointer in bits 7:0 and its ID in bits 15:8. The USB4 port capability
 * (ID 6) holds PORT_CS_19 at its dword 19, whose bit 0 is the downstream port reset. On the M1's routers, as read
 * on the bench: lane adapter 1, its lane capability at dword 17 pointing at the USB4 port capability at dword 20, so
 * PORT_CS_19 at dword 39, read 0x0000001e (on an M1 Mac). */
#define RT_SPACE_ADAPTER  1u
#define RT_ADP_CS_1       1u
#define RT_CAP_USB4_PORT  0x06u
#define RT_PORT_CS_18     18u
#define RT_PORT_CS_19     19u
#define RT_DPR_BIT        0u
#define RT_CAP_LINKS      16        /* capabilities followed at most */
#define RT_ADAPTER_MAX    63u       /* adapter numbers are 6 bits */
#define RT_DWORD_END      8192u     /* dword offsets are 13 bits */
#define RT_READ_MAX       64u
#define RT_PULSE_MS_MAX   1000u
#define RT_RELINK_MAX     120u
#define RT_PORTS_MAX      64u

struct ropts {
	const char *sub;
	int cable, yes;
	uint32_t route, adapter, space, dword, count, value, bit, ms;
	unsigned limit, relink;
};

static uint64_t g_gone_ns;              /* when the opened service's end was announced (atomic builtins) */

static void on_router_interest(void *ctx, io_service_t s, uint32_t type, void *arg)
{
	(void)ctx;
	(void)s;
	(void)arg;
	if (type == kIOMessageServiceIsTerminated)
		__atomic_store_n(&g_gone_ns, now_ns(), __ATOMIC_SEQ_CST);
}

static const char *space_name(uint32_t s)
{
	static const char *const n[] = { "hops", "adapter", "router", "counters" };
	return s < 4 ? n[s] : "unknown";
}

static const char *adapter_kind(uint32_t t)
{
	switch (t & 0xFFFFFFu) {
	case 0x000000: return "unused";
	case 0x000001: return "lane";
	case 0x000002: return "host-interface";
	case 0x0e0101: return "displayport-in";
	case 0x0e0102: return "displayport-out";
	case 0x100101: return "pcie-down";
	case 0x100102: return "pcie-up";
	case 0x200101: return "usb3-down";
	case 0x200102: return "usb3-up";
	default: return "other";
	}
}

static double ms_since(uint64_t t0)
{
	return (double)(now_ns() - t0) / 1e6;
}

/* The cable's channel 0 service (retained), with its pair of domain UUIDs and its registry entry; or, `want_key`
 * given, the channel 0 service of that pair of UUIDs whose entry is not `not_entry` (the cable's next service after
 * its link came back). 0 if none. */
static io_service_t cable_service(int cable, const char *want_key, uint64_t not_entry, char *key, size_t keyn,
				  uint64_t *entry)
{
	struct cable c[MAX_CABLES];
	int n = scan(c, MAX_CABLES);
	io_service_t out = 0;

	for (int i = 0; i < n; i++) {
		uint64_t id = 0;
		IORegistryEntryGetRegistryEntryID(c[i].svc, &id);
		if (!out && (want_key ? !strcmp(c[i].key, want_key) && id != not_entry : i == cable)) {
			out = c[i].svc;
			if (key)
				snprintf(key, keyn, "%s", c[i].key);
			if (entry)
				*entry = id;
		} else {
			IOObjectRelease(c[i].svc);
		}
	}
	return out;
}

static kern_return_t cfg_read(struct lane *l, uint32_t adapter, uint32_t space, uint32_t dword, uint32_t *v)
{
	uint64_t in[3] = { adapter, space, dword }, out = 0;
	uint32_t n = 1;
	kern_return_t r = IOConnectCallScalarMethod(l->conn, RTBM_SEL_CFG_READ, in, 3, &out, &n);

	*v = (uint32_t)out;
	return r == KERN_SUCCESS && n < 1 ? kIOReturnUnderrun : r;
}

static kern_return_t cfg_write(struct lane *l, uint32_t adapter, uint32_t space, uint32_t dword, uint32_t v)
{
	uint64_t in[4] = { adapter, space, dword, v };
	return IOConnectCallScalarMethod(l->conn, RTBM_SEL_CFG_WRITE, in, 4, NULL, NULL);
}

/* UNLOCK ROUTER, and the extension's refusal said plainly: both "not an administrator" and "router access off in
 * the property list" answer not-privileged, told apart here by this process's user and INFO's router_access. */
static int router_unlock(struct lane *l, const struct rtbm_info *inf)
{
	struct rtbm_unlock_out u;
	kern_return_t r = lane_unlock(l, RTBM_UNLOCK_ROUTER, &u);

	if (r == KERN_SUCCESS && (u.unlock & RTBM_UNLOCKED_ROUTER)) {
		printf("# UNLOCK ROUTER held (levels 0x%x)\n", u.unlock);
		return 0;
	}
	if (r != kIOReturnNotPrivileged)
		fail("UNLOCK ROUTER: 0x%x (%s)%s", (unsigned)r, rname(r), r == KERN_SUCCESS ? ": the level is not in the answer" :
		     "");
	else if (geteuid() != 0)
		fail("UNLOCK ROUTER refused (not-privileged): this process is not an administrator: run it as root (sudo)%s",
		     inf->router_access ? "" : "; router access is also off in the extension's property list");
	else if (!inf->router_access)
		fail("UNLOCK ROUTER refused (not-privileged): router access is off in the extension's property list (\"%s\" "
		     "missing or false; INFO router_access 0)", RTBM_PROP_ROUTER);
	else
		fail("UNLOCK ROUTER refused (not-privileged) although this process is root and INFO says router access is on");
	return -1;
}

/* Open `svc` (taken over; no claim: any lane state, an owner in another process included), INFO, UNLOCK ROUTER.
 * `notify`: ask for the notice of the service's end (the pulse's account of when the link went). */
static int router_open(struct lane *l, io_service_t svc, int notify, struct rtbm_info *inf)
{
	kern_return_t r;

	memset(l, 0, sizeof(*l));
	l->svc = svc;
	if ((r = IOServiceOpen(svc, mach_task_self(), 0, &l->conn)) != KERN_SUCCESS) {
		l->conn = 0;
		fail("IOServiceOpen: 0x%x (%s)", (unsigned)r, rname(r));
		return -1;
	}
	if (notify && (l->note_port = IONotificationPortCreate(kIOMainPortDefault))) {
		IONotificationPortSetDispatchQueue(l->note_port, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
		if (IOServiceAddInterestNotification(l->note_port, svc, kIOGeneralInterest, on_router_interest, NULL, &l->note) !=
		    KERN_SUCCESS)
			l->note = 0;
	}
	if ((r = lane_info(l, inf)) != KERN_SUCCESS) {
		fail("INFO: 0x%x (%s)", (unsigned)r, rname(r));
		return -1;
	}
	printf("# service: lane adapter %u, route string 0x%llx, router version 0x%x, lane state %s, router access %u in the "
	       "property list, this process %s root\n", inf->lane_port_number, (unsigned long long)inf->route_string,
	       inf->router_tb_version, stname(inf->state), inf->router_access, geteuid() == 0 ? "is" : "is not");
	return router_unlock(l, inf);
}

/* The dword of capability `id` in an adapter's configuration space, read only, at most RT_CAP_LINKS links: 1 found,
 * 0 the chain ends without it, -1 a read failed (said). */
static int find_cap(struct lane *l, uint32_t adapter, uint32_t id, uint32_t *at)
{
	uint32_t w, off;
	kern_return_t r;

	*at = 0;
	if ((r = cfg_read(l, adapter, RT_SPACE_ADAPTER, RT_ADP_CS_1, &w)) != KERN_SUCCESS) {
		fail("adapter %u: ADP_CS_1 (dword %u) unread: 0x%x (%s)", adapter, RT_ADP_CS_1, (unsigned)r, rname(r));
		return -1;
	}
	off = w & 0xFFu;
	for (int link = 0; off && link < RT_CAP_LINKS; link++) {
		if ((r = cfg_read(l, adapter, RT_SPACE_ADAPTER, off, &w)) != KERN_SUCCESS) {
			fail("adapter %u: capability header at dword %u unread: 0x%x (%s)", adapter, off, (unsigned)r, rname(r));
			return -1;
		}
		if (((w >> 8) & 0xFFu) == id) {
			*at = off;
			return 1;
		}
		off = w & 0xFFu;
	}
	return 0;
}

static int router_ports(struct lane *l, const struct rtbm_info *inf, int cable)
{
	struct rtbm_port p[RT_PORTS_MAX];
	size_t sz = sizeof(p);
	uint32_t pulse_dword = 0;
	kern_return_t r = IOConnectCallStructMethod(l->conn, RTBM_SEL_PORTS, NULL, 0, p, &sz);

	if (!expect("PORTS", r, KERN_SUCCESS))
		return -1;
	unsigned n = (unsigned)(sz / sizeof(p[0]));
	printf("# %u adapters of the router at cable %d (types as the USB4 adapter types)\n", n, cable);
	for (unsigned i = 0; i < n; i++) {
		int own = p[i].number == inf->lane_port_number;
		uint32_t cap, cs18 = 0, cs19 = 0;
		printf("adapter=%u type=0x%06x kind=%s state=0x%x max_in_hop=%u max_out_hop=%u%s\n", p[i].number,
		       p[i].adapter_type, adapter_kind(p[i].adapter_type), p[i].state, p[i].max_in_hop, p[i].max_out_hop,
		       own ? " cable_lane=1" : "");
		if ((p[i].adapter_type & 0xFFFFFFu) != 0x000001u || p[i].number > RT_ADAPTER_MAX)
			continue;
		int f = find_cap(l, p[i].number, RT_CAP_USB4_PORT, &cap);
		if (f <= 0) {
			if (!f)
				printf("#   adapter %u: no USB4 port capability in its chain\n", p[i].number);
			continue;
		}
		kern_return_t r18 = cfg_read(l, p[i].number, RT_SPACE_ADAPTER, cap + RT_PORT_CS_18, &cs18);
		kern_return_t r19 = cfg_read(l, p[i].number, RT_SPACE_ADAPTER, cap + RT_PORT_CS_19, &cs19);
		printf("#   adapter %u: USB4 port capability at dword %u; PORT_CS_18 (dword %u) 0x%08x (%s); PORT_CS_19 (dword %u) "
		       "0x%08x (%s), downstream port reset (bit 0) %u\n", p[i].number, cap, cap + RT_PORT_CS_18, cs18, rname(r18),
		       cap + RT_PORT_CS_19, cs19, rname(r19), cs19 & 1u);
		if (r18 != KERN_SUCCESS || r19 != KERN_SUCCESS)
			g_fail = 1;
		if (own)
			pulse_dword = cap + RT_PORT_CS_19;
	}
	if (pulse_dword)
		printf("# the link reset of this cable (as root): rtbm_tool router pulse %d 0 %u %u %u 10\n", cable,
		       inf->lane_port_number, pulse_dword, RT_DPR_BIT);
	else
		printf("# this cable's lane adapter (%u) showed no USB4 port capability: no pulse line\n", inf->lane_port_number);
	return 0;
}

static int router_read(struct lane *l, const struct ropts *o)
{
	for (uint32_t i = 0; i < o->count; i++) {
		uint32_t v;
		kern_return_t r = cfg_read(l, o->adapter, o->space, o->dword + i, &v);
		if (r != KERN_SUCCESS) {
			fail("CFG_READ adapter %u space %u dword %u: 0x%x (%s)", o->adapter, o->space, o->dword + i, (unsigned)r,
			     rname(r));
			return -1;
		}
		printf("adapter=%u space=%u(%s) dword=%u value=0x%08x\n", o->adapter, o->space, space_name(o->space), o->dword + i,
		       v);
	}
	return 0;
}

static int router_write(struct lane *l, const struct ropts *o)
{
	uint32_t before, after;
	kern_return_t r = cfg_read(l, o->adapter, o->space, o->dword, &before);

	if (r != KERN_SUCCESS) {
		fail("CFG_READ before the write: 0x%x (%s): nothing written", (unsigned)r, rname(r));
		return -1;
	}
	printf("write step=read adapter=%u space=%u(%s) dword=%u value=0x%08x\n", o->adapter, o->space, space_name(o->space),
	       o->dword, before);
	r = cfg_write(l, o->adapter, o->space, o->dword, o->value);
	printf("write step=write value=0x%08x result=0x%x(%s)\n", o->value, (unsigned)r, rname(r));
	expect("CFG_WRITE", r, KERN_SUCCESS);
	r = cfg_read(l, o->adapter, o->space, o->dword, &after);
	if (r == KERN_SUCCESS)
		printf("write step=read value=0x%08x\n", after);
	else
		fail("CFG_READ after the write: 0x%x (%s)", (unsigned)r, rname(r));
	return 0;
}

/* After a pulse whose write-back or read found the service gone: the cable's next service (same pair of domain
 * UUIDs, another registry entry), looked for every 250 ms up to o->relink seconds, opened (no claim), unlocked,
 * and the register read once: the bit must read 0. */
static void relink_read(const char *key, uint64_t old_entry, const struct ropts *o, uint32_t mask)
{
	struct lane l;
	struct rtbm_info inf;
	io_service_t s = 0;
	uint64_t t0 = now_ns(), entry = 0;
	uint32_t v;
	kern_return_t r;

	for (unsigned i = 0; i <= o->relink * 4u && !g_stop; i++) {
		if ((s = cable_service(-1, key, old_entry, NULL, 0, &entry)))
			break;
		nap_us(250000);
	}
	if (!s) {
		fail("no new service of this cable within %u s: the link has not come back (yet); the register is not read",
		     o->relink);
		return;
	}
	printf("# the cable's new service after %.1f s (entry 0x%llx)\n", ms_since(t0) / 1000.0, (unsigned long long)entry);
	if (!router_open(&l, s, 0, &inf)) {
		r = cfg_read(&l, o->adapter, RT_SPACE_ADAPTER, o->dword, &v);
		if (r == KERN_SUCCESS) {
			printf("pulse step=relink-read adapter=%u dword=%u value=0x%08x bit%u=%u\n", o->adapter, o->dword, v, o->bit,
			       (v & mask) ? 1u : 0u);
			check(!(v & mask), "bit %u of adapter %u dword %u reads %u on the cable's new service", o->bit, o->adapter,
			      o->dword, (v & mask) ? 1u : 0u);
		} else {
			fail("CFG_READ on the new service: 0x%x (%s)", (unsigned)r, rname(r));
		}
	}
	lane_close(&l);
}

/* read; set the bit; one sleep of o->ms; write the word back as read (the bit clear), whatever came before; read.
 * Every value and answer printed with its time from the set. */
static void router_pulse(struct lane *l, const struct rtbm_info *inf, const struct ropts *o, const char *key,
			 uint64_t entry)
{
	uint32_t mask = 1u << o->bit, before, back = 0, cap = 0;
	int own = o->adapter == inf->lane_port_number, f, dpr;
	kern_return_t rs, rw, rr;
	uint64_t t0, gone;

	/* what the named register is (read only): this cable's lane adapter, PORT_CS_19 of its USB4 port capability, bit 0 */
	if ((f = find_cap(l, o->adapter, RT_CAP_USB4_PORT, &cap)) < 0)
		return;
	dpr = f > 0 && o->dword == cap + RT_PORT_CS_19 && o->bit == RT_DPR_BIT;
	if (f > 0)
		printf("# adapter %u (%s %u): USB4 port capability at dword %u, PORT_CS_19 at dword %u; dword %u bit %u is %s\n",
		       o->adapter, own ? "this cable's lane adapter, INFO" : "NOT this cable's lane adapter, which is", inf->lane_port_number,
		       cap, cap + RT_PORT_CS_19, o->dword, o->bit, dpr ? "the downstream port reset" : "NOT the downstream port reset");
	else
		printf("# adapter %u (%s %u): no USB4 port capability in its chain\n", o->adapter,
		       own ? "this cable's lane adapter, INFO" : "NOT this cable's lane adapter, which is", inf->lane_port_number);
	if (!(own && dpr) && !o->yes) {
		fail("refused: not the downstream port reset of this cable's lane adapter; --yes pulses it anyway (nothing "
		     "written)");
		return;
	}
	if ((rr = cfg_read(l, o->adapter, RT_SPACE_ADAPTER, o->dword, &before)) != KERN_SUCCESS) {
		fail("CFG_READ adapter %u dword %u: 0x%x (%s): nothing written", o->adapter, o->dword, (unsigned)rr, rname(rr));
		return;
	}
	printf("pulse step=read adapter=%u space=1(adapter) dword=%u value=0x%08x bit%u=%u\n", o->adapter, o->dword, before,
	       o->bit, (before & mask) ? 1u : 0u);
	if (before & mask) {
		fail("bit %u reads 1 already: a pulse would not leave the register as it found it; nothing written", o->bit);
		return;
	}
	fflush(stdout);
	t0 = now_ns();
	rs = cfg_write(l, o->adapter, RT_SPACE_ADAPTER, o->dword, before | mask);
	printf("pulse step=set value=0x%08x result=0x%x(%s) t_ms=%.1f\n", before | mask, (unsigned)rs, rname(rs), ms_since(t0));
	/* one sleep (a signal shortens it); the write-back is made in every case, a refused set included */
	nap_us(o->ms * 1000u);
	rw = cfg_write(l, o->adapter, RT_SPACE_ADAPTER, o->dword, before);
	printf("pulse step=clear value=0x%08x result=0x%x(%s) t_ms=%.1f\n", before, (unsigned)rw, rname(rw), ms_since(t0));
	rr = cfg_read(l, o->adapter, RT_SPACE_ADAPTER, o->dword, &back);
	if (rr == KERN_SUCCESS)
		printf("pulse step=read value=0x%08x bit%u=%u result=0x%x(%s) t_ms=%.1f\n", back, o->bit, (back & mask) ? 1u : 0u,
		       (unsigned)rr, rname(rr), ms_since(t0));
	else
		printf("pulse step=read value=- result=0x%x(%s) t_ms=%.1f\n", (unsigned)rr, rname(rr), ms_since(t0));
	nap_us(50000);                          /* the notice of the service's end, if the link went, has time to come */
	if ((gone = __atomic_load_n(&g_gone_ns, __ATOMIC_SEQ_CST)))
		printf("# the service's end was announced %.1f ms after the set: the link went\n", (double)(gone - t0) / 1e6);
	if (!expect("CFG_WRITE setting the bit", rs, KERN_SUCCESS))
		return;
	if (rw == KERN_SUCCESS && rr == KERN_SUCCESS) {
		check(!(back & mask), "bit %u reads 0 after the pulse (the register 0x%08x, 0x%08x before)%s", o->bit, back,
		      before, gone ? "" : "; the service is still there (the link did not go)");
		if (back != before)
			printf("# other bits of the register changed meanwhile (0x%08x to 0x%08x): not this tool's writes\n", before,
			       back);
		return;
	}
	printf("# the write-back answered %s and the read %s: the service is going or gone (on an M1 Mac the write-back 12 ms "
	       "later found it gone, and the bit read 0 afterwards)\n", rname(rw), rname(rr));
	if (!o->relink) {
		untested("the register after the link's return: not read (--relink 0)");
		return;
	}
	lane_close(l);
	relink_read(key, entry, o, mask);
}

static int router_parse(int argc, char **argv, struct ropts *o)
{
	unsigned v[8], n = 0;

	memset(o, 0, sizeof(*o));
	o->relink = 10;
	o->count = 1;
	if (argc < 4)
		return -1;
	o->sub = argv[2];
	for (int i = 3; i < argc; i++) {
		if (!strcmp(argv[i], "--yes")) {
			o->yes = 1;
		} else if (!strcmp(argv[i], "--limit") || !strcmp(argv[i], "--relink")) {
			unsigned x;
			if (i + 1 >= argc || num(argv[i + 1], &x))
				return -1;
			if (!strcmp(argv[i], "--limit"))
				o->limit = x;
			else
				o->relink = x;
			i++;
		} else if (n < 8 && !num(argv[i], &v[n])) {
			n++;
		} else {
			return -1;
		}
	}
	if (n < 1 || v[0] >= MAX_CABLES || o->relink > RT_RELINK_MAX)
		return -1;
	o->cable = (int)v[0];
	if (!strcmp(o->sub, "ports"))
		return n == 1 ? 0 : -1;
	if (n < 5)
		return -1;
	o->route = v[1];
	o->adapter = v[2];
	if (o->adapter > RT_ADAPTER_MAX)
		return -1;
	if (!strcmp(o->sub, "read") || !strcmp(o->sub, "write")) {
		o->space = v[3];
		o->dword = v[4];
		if (!strcmp(o->sub, "read") && n == 6)
			o->count = v[5];
		else if (!strcmp(o->sub, "write") && n == 6)
			o->value = v[5];
		else if (n != 5 || !strcmp(o->sub, "write"))
			return -1;
		return o->space > 3 || o->dword >= RT_DWORD_END || !o->count || o->count > RT_READ_MAX ||
		       o->count > RT_DWORD_END - o->dword ? -1 : 0;
	}
	if (!strcmp(o->sub, "pulse")) {
		if (n != 6)
			return -1;
		o->space = RT_SPACE_ADAPTER;
		o->dword = v[3];
		o->bit = v[4];
		o->ms = v[5];
		return o->dword >= RT_DWORD_END || o->bit > 31 || !o->ms || o->ms > RT_PULSE_MS_MAX ? -1 : 0;
	}
	return -1;
}

static int cmd_router(int argc, char **argv)
{
	struct ropts o;
	struct lane l;
	struct rtbm_info inf;
	char key[84], verdict_name[32];
	uint64_t entry = 0;
	io_service_t s;

	if (router_parse(argc, argv, &o))
		return usage();
	snprintf(verdict_name, sizeof(verdict_name), "router %s", o.sub);
	if (strcmp(o.sub, "ports") && o.route != 0) {
		printf("route 0x%x refused: the extension's router calls reach only the router at the cable (route 0); nothing "
		       "opened\n", o.route);
		return 2;
	}
	if (!strcmp(o.sub, "write") && !o.yes) {
		printf("router write changes the router's configuration: give --yes to make it (nothing opened, nothing "
		       "written)\n");
		return 2;
	}
	signals(o.limit ? o.limit : 20 + (!strcmp(o.sub, "pulse") ? o.relink : 0));
	memset(&l, 0, sizeof(l));
	if (!(s = cable_service(o.cable, NULL, 0, key, sizeof(key), &entry))) {
		fail("no service of interface 4 for cable %d (rtbm_tool list shows them)", o.cable);
		return verdict(verdict_name);
	}
	printf("# cable %d: domains %s, channel 0's service (entry 0x%llx), opened without a claim\n", o.cable, key,
	       (unsigned long long)entry);
	if (router_open(&l, s, !strcmp(o.sub, "pulse"), &inf))
		goto out;
	if (!strcmp(o.sub, "ports"))
		router_ports(&l, &inf, o.cable);
	else if (!strcmp(o.sub, "read"))
		router_read(&l, &o);
	else if (!strcmp(o.sub, "write"))
		router_write(&l, &o);
	else
		router_pulse(&l, &inf, &o, key, entry);
out:
	lane_close(&l);
	return verdict(verdict_name);
}

int main(int argc, char **argv)
{
	struct opts o;
	const char *cmd;
	int need_mode, need_cable;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc >= 2 && !strcmp(argv[1], "router"))
		return cmd_router(argc, argv);
	if (argc < 2 || parse(argc, argv, &o))
		return usage();
	cmd = argv[1];
	need_mode = !strcmp(cmd, "maps") || !strcmp(cmd, "quiet") || !strcmp(cmd, "hold") || !strcmp(cmd, "sink") ||
		    !strcmp(cmd, "adopt");
	need_cable = strcmp(cmd, "list") != 0;
	if ((need_mode && !o.mode) || (need_cable && o.cable < 0))
		return usage();
	if (!strcmp(cmd, "revoke") || !strncmp(cmd, "_revoke", 7)) {
		if (o.mode && o.mode != RTBM_MODE_RING)
			return usage();
		o.mode = RTBM_MODE_RING;
		if (!o.wait_peer)
			o.wait_peer = 10;
	}
	signals(o.limit ? o.limit : default_limit(cmd, &o));

	if (!strcmp(cmd, "list"))
		return cmd_list();
	if (!strcmp(cmd, "info"))
		return cmd_info(&o);
	if (!strcmp(cmd, "maps"))
		return cmd_maps(&o);
	if (!strcmp(cmd, "quiet")) {
		if (o.eager) {
			fprintf(stderr, "quiet tests the quiet stage, which the eager claim (--eager) does not have\n");
			return 2;
		}
		return cmd_quiet(&o);
	}
	if (!strcmp(cmd, "revoke"))
		return cmd_revoke(argc, argv, &o);
	if (!strcmp(cmd, "_revoke-store"))
		return cmd_revoke_child(&o, 1);
	if (!strcmp(cmd, "_revoke-test"))
		return cmd_revoke_child(&o, 0);
	if (!strcmp(cmd, "hold"))
		return cmd_hold(&o);
	if (!strcmp(cmd, "sink"))
		return cmd_sink(&o);
	if (!strcmp(cmd, "adopt"))
		return cmd_adopt(&o);
	if (!strcmp(cmd, "teardown"))
		return cmd_teardown(&o);
	return usage();
}
