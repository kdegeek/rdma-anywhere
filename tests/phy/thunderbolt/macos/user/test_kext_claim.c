// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * test_kext_claim - the Mac link's claim against the extension rdmany_tb, which hands a parked lane over only once the
 * transmit frames its previous owner left pending have left, and answers "busy" until then (kmed_claim in
 * kernel-mediated mode, the link core's lcore_claim in ring mode). Those frames leave when the peer's next process opens
 * its end of the same wire hops, which may wait for this process first (the stock reliable ping-pong's client), so the
 * link must not wait for them inside its open: it opens without its lane, sends nothing and hands out nothing
 * meanwhile, makes the claim again every 2 ms at its calls, takes the lane once the claim is answered with it, and is
 * given up if that has not happened within RDMANY_TB_ADOPT_WAIT_MS (5 s by default; 0: the open fails at once, EBUSY).
 * A link so given up has never carried a frame either way: rx_next and tx_ctl answer -ENOLINK (link.h) at every call
 * from then on, the others no space, nothing or an error, and none touches the lane's maps, some of which were never
 * made (a striped link's probes and hello copies call a lane again whatever it answered).
 *
 * A claim refused because the lane is taken (ExclusiveAccess) is said in one plain line by its cause, as INFO tells it
 * after the refusal (tbk4_taken): another process holds the cable (the Linux link's sentence, word for word, naming the
 * device the provider gave the cable: rdmany_link_tb_macos_name), a lane an earlier process left parked there, this process's
 * own other link; and an open the extension's service refuses is never said to be a holder's. The cases busy-* and
 * attach-refused pin those lines; busy-holder and busy-second-channel must fail when the refusal is said without
 * INFO's look (RDMANY_TEST_TB_NO_OWNER_LOOK=1, the suite's build only: macos/tests/kext_run.sh). A claim refused as not
 * privileged or not permitted is said by what refused it (tbk4_refused), the trust ceiling only where it is the cause:
 * the case claim-refused, which must fail when every such refusal is said as the ceiling, as before
 * (RDMANY_TEST_TB_REFUSAL_AS_CEILING=1).
 *
 * phy/thunderbolt/macos/user/tb_link_macos.c is included whole and its open path and calls are driven over a fake extension: the test answers
 * IOServiceOpen, INFO, CLAIM, MAP, UNMAP, SEND, POST, KEEP and IOServiceClose itself, with buffers of its own, and the
 * registry's few calls that find a cable's second service. On Linux it builds over macos/tests/stub (stand-in
 * declarations, not Apple's headers), and the test defines the other macOS calls the file makes (the cable scan, the
 * threads' classes), none of which these cases reach; on a Mac it builds over the SDK, and only the extension's calls
 * and those of the registry are the test's (rdmany/engine/Makefile, kextcheck). No extension, no cable.
 *
 * test_kext_claim [case...]: the cases named (all with none), each ending with its verdict line ("<case> ok" or
 * "<case> FAILED"); a failed check prints "[kext] FAIL test_kext_claim.c:<line>: <what>" (tests/verdicts.sh, must_fail).
 */
#include "tb_link_macos.c"

#include <stdalign.h>
#include <unistd.h>

void (*rdmany_link_thread_hook)(const char *role, unsigned period_us);

/* ---- the fake extension ------------------------------------------------------------------- */

#define F_RING_MAX 512u

static struct {
	/* the script */
	int busy;                       /* claims answered busy before one succeeds; -1: every one */
	kern_return_t other;            /* from claim other_at on, this answer (0: none) */
	int other_at;
	uint32_t result;                /* RTBM_CLAIM_FRESH or RTBM_CLAIM_ADOPTED */
	uint64_t logged;                /* the status page's rx_frames at the claim: on a fresh lane, frames the extension
					 * logged during it (entries 0 to logged - 1 written); on an adopted one, its count */
	uint64_t sunk;                  /* the status page's sunk at the claim */
	uint32_t tx_pending;            /* the answer's */
	uint32_t rx_slots;              /* kernel mode: the answer's (0: one fewer than the ring, 512 at most) */
	uint32_t rx_given;              /* ring mode: receive descriptors the answer's indexes give (0: ring - 1) */
	uint64_t frames_done;           /* the status page's tx_frames_done at the claim */
	uint32_t ceiling;               /* the trust ceiling INFO answers (f_reset: 2) */
	uint32_t claim_ceiling;         /* the one a claim's answer carries (f_reset: 2) */
	/* The services: 5 the cable's first (channel 0), 6 its second (channel 1), whose connections are 45 and 46 */
	kern_return_t open_fail;        /* IOServiceOpen's answer (0: a connection) */
	int sibling;                    /* the registry shows the cable's second service (tbk_sibling) */
	unsigned iter_at;
	struct {
		int taken;              /* every CLAIM on this service answers ExclusiveAccess */
		uint32_t flags, state, pending, claim_flags;    /* what its INFO says of the lane */
	} ch[2];
	/* what was seen */
	int claims, infos, maps, unmaps, sends, posts, post_rx, post_tx, keeps, closes, others, opens;
	int tx_maps;                    /* maps of the transmit buffer handed out */
	double claim_ms[64];            /* the time of each claim, ms from the test's open */
	uint32_t ring;                  /* the ring of the last claim */
	IOServiceInterestCallback cb;   /* the link's notice of the service's end */
	void *cb_ref;
} F;

static alignas(16384) uint8_t f_status[RTBM_STATUS_BYTES];
static alignas(16384) uint8_t f_tx[RTBM_TX_BYTES];
static alignas(16384) uint8_t f_rx[RTBM_RX_BYTES];
static alignas(16384) uint8_t f_txd[F_RING_MAX * 16], f_rxd[F_RING_MAX * 16];
static alignas(16384) uint8_t f_txr[RTBM_REG_PAGE], f_rxr[RTBM_REG_PAGE];
static char f_port;
static double f_t0;

static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void f_reset(void)
{
	memset(&F, 0, sizeof(F));
	F.result = RTBM_CLAIM_FRESH;
	F.ceiling = F.claim_ceiling = RTBM_TRUST_REGS;
	memset(f_status, 0, sizeof(f_status));
	memset(f_txd, 0, sizeof(f_txd));
	memset(f_rxd, 0, sizeof(f_rxd));
	memset(f_txr, 0, sizeof(f_txr));
	memset(f_rxr, 0, sizeof(f_rxr));
	/* the rings' control words: valid, end-to-end flow control */
	*(uint32_t *)(f_txr + 0x10) = (1u << 31) | (1u << 28);
	*(uint32_t *)(f_rxr + 0x10) = (1u << 31) | (1u << 28);
}

kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect)
{
	(void)owningTask;
	(void)type;
	F.opens++;
	if (F.open_fail)
		return F.open_fail;
	*connect = 40 + service;
	return KERN_SUCCESS;
}

/* The registry, as far as a cable's second service (tbk_sibling): with F.sibling, service 5 (the cable's first) has a
 * parent, the link object 7, whose one child is service 6, of the second service's class. Nothing else is there. */
kern_return_t IORegistryEntryGetParentEntry(io_registry_entry_t e, const char *p, io_registry_entry_t *o)
{
	(void)p;
	*o = F.sibling && e == 5 ? 7 : 0;
	return *o ? KERN_SUCCESS : KERN_FAILURE;
}

kern_return_t IORegistryEntryGetChildIterator(io_registry_entry_t e, const char *p, io_iterator_t *it)
{
	(void)p;
	*it = F.sibling && e == 7 ? 8 : 0;
	F.iter_at = 0;
	return *it ? KERN_SUCCESS : KERN_FAILURE;
}

io_object_t IOIteratorNext(io_iterator_t it)
{
	return it == 8 && !F.iter_at++ ? 6 : 0;
}

boolean_t IOObjectConformsTo(io_object_t o, const char *c)
{
	return o == 6 && !strcmp(c, RTBM_CLASS_LANE1);
}

kern_return_t IOServiceClose(io_connect_t connect)
{
	(void)connect;
	F.closes++;
	return KERN_SUCCESS;
}

kern_return_t IOObjectRelease(io_object_t object)
{
	(void)object;
	return KERN_SUCCESS;
}

IONotificationPortRef IONotificationPortCreate(mach_port_t mainPort)
{
	(void)mainPort;
	return (IONotificationPortRef)(void *)&f_port;
}

void IONotificationPortDestroy(IONotificationPortRef notify)
{
	(void)notify;
}

void IONotificationPortSetDispatchQueue(IONotificationPortRef notify, dispatch_queue_t queue)
{
	(void)notify;
	(void)queue;
}

kern_return_t IOServiceAddInterestNotification(IONotificationPortRef notifyPort, io_service_t service,
					       const char *interestType, IOServiceInterestCallback callback,
					       void *refCon, io_object_t *notification)
{
	(void)notifyPort;
	(void)service;
	(void)interestType;
	F.cb = callback;
	F.cb_ref = refCon;
	*notification = 42;
	return KERN_SUCCESS;
}

kern_return_t IOConnectCallStructMethod(mach_port_t connection, uint32_t selector, const void *inputStruct,
					size_t inputStructCnt, void *outputStruct, size_t *outputStructCnt)
{
	int ch = connection == 46;

	if (selector == RTBM_SEL_INFO) {
		struct rtbm_info *i = outputStruct;

		F.infos++;
		memset(i, 0, *outputStructCnt);
		i->abi = RTBM_ABI;
		i->trust_ceiling = F.ceiling;
		i->channel = (uint32_t)ch;
		i->flags = F.ch[ch].flags;
		i->state = F.ch[ch].state;
		i->tx_pending = F.ch[ch].pending;
		i->claim_flags = F.ch[ch].claim_flags;
		*outputStructCnt = sizeof(*i);
		return KERN_SUCCESS;
	}
	if (selector == RTBM_SEL_CLAIM) {
		const struct rtbm_claim *cl = inputStruct;
		struct rtbm_claim_out *co = outputStruct;
		uint32_t ring = cl->ring_size ? cl->ring_size : RTBM_RING_DEFAULT;

		if (inputStructCnt != sizeof(*cl) || *outputStructCnt < sizeof(*co))
			return kIOReturnBadArgument;
		if (F.claims < 64)
			F.claim_ms[F.claims] = now_ms() - f_t0;
		F.claims++;
		F.ring = ring;
		if (F.ch[ch].taken)
			return kIOReturnExclusiveAccess;
		if (F.other && F.claims >= F.other_at)
			return F.other;
		if (F.busy) {
			if (F.busy > 0)
				F.busy--;
			return kIOReturnBusy;
		}
		memset(co, 0, sizeof(*co));
		co->result = F.result;
		co->state = RTBM_ST_QUIET;
		co->hop_out = co->hop_in = 9;
		co->ring_size = ring;
		co->tx_pending = F.tx_pending;
		co->trust_ceiling = F.claim_ceiling;
		co->rx_slots = F.rx_slots ? F.rx_slots : ring - 1 < RTBM_RX_SLOTS ? ring - 1 : RTBM_RX_SLOTS;
		co->tx_slots = RTBM_TX_SLOTS;
		co->rx_tail = 0;
		co->rx_head = F.rx_given ? F.rx_given : ring - 1;
		*outputStructCnt = sizeof(*co);
		/* the status page as a claim leaves it */
		struct rtbm_status *st = (struct rtbm_status *)f_status;
		st->link_alive = 1;
		st->status_abi = RTBM_ABI;
		st->tx_frames_done = F.frames_done;
		st->log_from_start = F.result == RTBM_CLAIM_FRESH;
		st->sunk = F.sunk;
		if (F.logged) {
			/* frames logged while the claim ran (a fresh lane: entries from 0, slots from 0), or the count an adopted
			 * lane's log stands at */
			uint32_t *log = (uint32_t *)(f_status + RTBM_RX_LOG_OFFSET);

			for (uint64_t n = 0; F.result == RTBM_CLAIM_FRESH && n < F.logged && n < RTBM_RX_LOG; n++) {
				memset(f_rx + (size_t)n * RTBM_FRAME, 0xA0 + (int)n, 64);
				log[n] = RTBM_LOG_ENTRY((uint32_t)n, 64u, 3, 1, 0);
			}
			__atomic_store_n(&st->rx_frames, F.logged, __ATOMIC_RELEASE);
		}
		return KERN_SUCCESS;
	}
	F.others++;
	return kIOReturnUnsupported;
}

kern_return_t IOConnectCallScalarMethod(mach_port_t connection, uint32_t selector, const uint64_t *input,
					uint32_t inputCnt, uint64_t *output, uint32_t *outputCnt)
{
	(void)connection;
	(void)inputCnt;
	if (selector == RTBM_SEL_MAP) {
		void *a = NULL;
		size_t n = 0;

		switch (input[0]) {
		case RTBM_MEM_STATUS: a = f_status; n = sizeof(f_status); break;
		case RTBM_MEM_TX: a = f_tx; n = sizeof(f_tx); F.tx_maps++; break;
		case RTBM_MEM_RX: a = f_rx; n = sizeof(f_rx); break;
		case RTBM_MEM_TX_DESC: a = f_txd; n = sizeof(f_txd); break;
		case RTBM_MEM_RX_DESC: a = f_rxd; n = sizeof(f_rxd); break;
		case RTBM_MEM_TX_REGS: a = f_txr; n = sizeof(f_txr); break;
		case RTBM_MEM_RX_REGS: a = f_rxr; n = sizeof(f_rxr); break;
		default: F.others++; return kIOReturnNotPermitted;
		}
		F.maps++;
		if (!output || !outputCnt || *outputCnt < 2)
			return kIOReturnBadArgument;
		output[0] = (uint64_t)(uintptr_t)a;
		output[1] = n;
		*outputCnt = 2;
		return KERN_SUCCESS;
	}
	if (selector == RTBM_SEL_UNMAP) {
		F.unmaps++;
		return KERN_SUCCESS;
	}
	if (selector == RTBM_SEL_SEND) {
		F.sends++;
		return KERN_SUCCESS;
	}
	if (selector == RTBM_SEL_KEEP) {
		F.keeps++;
		return KERN_SUCCESS;
	}
	F.others++;
	return kIOReturnUnsupported;
}

kern_return_t IOConnectCallMethod(mach_port_t connection, uint32_t selector, const uint64_t *input, uint32_t inputCnt,
				  const void *inputStruct, size_t inputStructCnt, uint64_t *output, uint32_t *outputCnt,
				  void *outputStruct, size_t *outputStructCnt)
{
	(void)connection;
	(void)input;
	(void)inputCnt;
	(void)outputStruct;
	(void)outputStructCnt;
	if (selector == RTBM_SEL_POST && inputStructCnt == sizeof(struct rtbm_post)) {
		const struct rtbm_post *p = inputStruct;

		F.posts++;
		if (p->ring == RTBM_RING_RX)
			F.post_rx += (int)p->count;
		else
			F.post_tx += (int)p->count;
		if (output && outputCnt && *outputCnt >= 1) {
			output[0] = RTBM_ST_QUIET;
			*outputCnt = 1;
		}
		return KERN_SUCCESS;
	}
	F.others++;
	return kIOReturnUnsupported;
}

#ifdef KEXT_STUB
/* Linux: the other macOS calls tb_link_macos.c makes, none of which these cases reach but the threads' classes (asked
 * for nothing here: RDMANY_TB_QOS unset) */
const mach_port_t kIOMainPortDefault = 0;
const CFAllocatorRef kCFAllocatorDefault = NULL;
mach_port_t mach_task_self(void) { return 1; }
uint64_t mach_absolute_time(void) { return (uint64_t)(now_ms() * 1e6); }
kern_return_t mach_timebase_info(mach_timebase_info_data_t *info) { info->numer = info->denom = 1; return KERN_SUCCESS; }
kern_return_t thread_policy_set(thread_act_t t, uint32_t f, thread_policy_t p, natural_t n) { (void)t; (void)f; (void)p; (void)n; return KERN_FAILURE; }
int pthread_get_qos_class_np(pthread_t t, qos_class_t *q, int *r) { (void)t; *q = QOS_CLASS_DEFAULT; *r = 0; return 0; }
int pthread_set_qos_class_self_np(qos_class_t q, int r) { (void)q; (void)r; return 0; }
mach_port_t pthread_mach_thread_np(pthread_t t) { (void)t; return 2; }
dispatch_queue_t dispatch_get_global_queue(intptr_t i, uintptr_t f) { (void)i; (void)f; return NULL; }
void CFRelease(CFTypeRef cf) { (void)cf; }
CFTypeID CFGetTypeID(CFTypeRef cf) { (void)cf; return 0; }
CFTypeID CFStringGetTypeID(void) { return 1; }
bool CFStringGetCString(CFStringRef s, char *b, CFIndex n, CFStringEncoding e) { (void)s; (void)b; (void)n; (void)e; return false; }
CFStringRef kext_stub_cfstr(const char *s) { return (CFStringRef)(const void *)s; }
kern_return_t IOObjectRetain(io_object_t o) { (void)o; return KERN_SUCCESS; }
CFMutableDictionaryRef IOServiceMatching(const char *n) { (void)n; return NULL; }
kern_return_t IOServiceGetMatchingServices(mach_port_t m, CFDictionaryRef d, io_iterator_t *it) { (void)m; (void)d; *it = 0; return KERN_FAILURE; }
CFTypeRef IORegistryEntryCreateCFProperty(io_registry_entry_t e, CFStringRef k, CFAllocatorRef a, IOOptionBits o) { (void)e; (void)k; (void)a; (void)o; return NULL; }
#endif

/* ---- the cases ---------------------------------------------------------------------------- */

static int fails;

/* a failed check: "[kext] FAIL <file>:<line>: <what>", the form tests/verdicts.sh's must_fail looks for */
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("[kext] FAIL test_kext_claim.c:%d: ", __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } else { printf("ok:   "); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define KEY             "11111111-AAAA|22222222-BBBB"   /* the cable of every case, this host its end 1 */
/* The lines a user reads at a claim refused because the lane is taken (tbk4_taken), after "rdmany: <device>: ". HELD is
 * the Linux link's sentence, word for word. */
#define HELD            "the cable is held by another process; this release allows one process per cable: end that " \
			"process, or use another cable"
#define PARKED_FRAMES   "a lane left by an earlier process still holds frames for the peer; it is freed when the peer's " \
			"next process opens its end of the cable, or by the extension itself once they have not moved for 2 s " \
			"(docs/troubleshooting.md)"
#define PARKED_KEPT     "a lane an earlier process kept for the peer (RDMANY_TB_KEEP=1) is parked on this cable under " \
			"another geometry or mode; root can tear it down: sudo rtbm_tool teardown 0 0 (docs/troubleshooting.md)"
#define PARKED_SINK     "a lane left by an earlier process is still parked on this cable, with nothing pending; the " \
			"extension frees it by itself within a few seconds: try again then (docs/troubleshooting.md)"
#define TAKEN           "the cable's lane is taken, by another process or by a lane an earlier process left there; try " \
			"again in a few seconds (docs/troubleshooting.md)"
#define OPEN_REFUSED    "the rdmany_tb extension's service for this cable could not be opened: the cable may be going " \
			"away, or this process may not open it (a sandbox)"
#define KEY_UNNAMED     "33333333-CCCC|44444444-DDDD"   /* a cable the provider never named */
/* The lines a user reads at a claim refused as not privileged or not permitted (tbk4_refused), after "rdmany: <device>: ",
 * and the trust ceiling's line where the ceiling is the cause (tbk4_ceiling) */
#define REFUSED_KEEP    "the rdmany_tb extension refused this process the cable: a lane kept between processes " \
			"(RDMANY_TB_KEEP=1) is an administrator's to ask, and this process is not one: unset RDMANY_TB_KEEP"
#define REFUSED_GROUP   "the rdmany_tb extension refused this process the cable: only an administrator or a member of the " \
			"group its property list names (\"rdmany_tb Group\") may claim a lane, and this process is neither"
#define REFUSED_QFLAGS  "the rdmany_tb extension refused the claim: kernel-mediated mode with queue flags other than an " \
			"ordinary lane's (RDMANY_TB_QFLAGS) needs its trust ceiling at 2, and this extension's is 1 " \
			"(\"rdmany_tb Trust Ceiling\" in its property list): unset RDMANY_TB_QFLAGS"
#define REFUSED_ADMIN   "the rdmany_tb extension refused the claim as not privileged, for a reason this library does not " \
			"know: this process is an administrator, and the trust ceiling (2) allows ring mode"
#define REFUSED_LEAKED  "the rdmany_tb extension refuses every claim on this ring pair until the Mac restarts: a teardown " \
			"there gave up waiting (state leaked)"
#define REFUSED_PERM    "the rdmany_tb extension refused the claim as not permitted, which it answers to a client that " \
			"owns a lane already, or to a claim from another task than the one that opened its service when its " \
			"property list names a group (\"rdmany_tb Group\")"
#define CEILING_1       "rdmany: tb 0: ring mode needs the extension's trust ceiling at 2 (writable descriptors and register " \
			"pages), and this extension's is 1 (\"rdmany_tb Trust Ceiling\" in its property list): ring mode " \
			"refused; RDMANY_TB_MODE=kernel needs no ceiling\n"

/* An open over the fake extension of the link named `spec` on the cable `key`: its result and how long it took; *out
 * the link when the open succeeded. */
static int open_link_at(const char *spec, const char *key, const char *mode, const char *wait_ms, struct tbk **out,
			double *ms)
{
	struct tbk *k = calloc(1, sizeof(*k));
	struct tbk_cand cand = { .service = 5, .port = 1, .cable_id = 3 };
	double t0;
	int ret;

	snprintf(cand.key, sizeof(cand.key), "%s", key);

	*out = NULL;
	if (!k)
		return -ENOMEM;
	if (mode)
		setenv("RDMANY_TB_MODE", mode, 1);
	else
		unsetenv("RDMANY_TB_MODE");
	if (wait_ms)
		setenv("RDMANY_TB_ADOPT_WAIT_MS", wait_ms, 1);
	else
		unsetenv("RDMANY_TB_ADOPT_WAIT_MS");
	t0 = f_t0 = now_ms();
	ret = tbk4_open(k, spec, &cand);        /* a failed open has closed and freed the link */
	*ms = now_ms() - t0;
	if (!ret)
		*out = k;
	return ret;
}

static int open_link(const char *mode, const char *wait_ms, struct tbk **out, double *ms)
{
	return open_link_at("0", KEY, mode, wait_ms, out, ms);
}

/* What the link writes to stderr between err_begin and err_end, kept (and written out again after, so that the log
 * keeps it in its place). */
static char g_err[16384];
static int g_err_saved = -1;
static FILE *g_err_tmp;

static void err_begin(void)
{
	fflush(stderr);
	g_err_tmp = tmpfile();
	g_err_saved = g_err_tmp ? dup(2) : -1;
	if (g_err_saved >= 0)
		dup2(fileno(g_err_tmp), 2);
}

static const char *err_end(void)
{
	size_t n = 0;

	fflush(stderr);
	if (g_err_saved >= 0) {
		dup2(g_err_saved, 2);
		close(g_err_saved);
		g_err_saved = -1;
	}
	if (g_err_tmp) {
		rewind(g_err_tmp);
		n = fread(g_err, 1, sizeof(g_err) - 1, g_err_tmp);
		fclose(g_err_tmp);
		g_err_tmp = NULL;
	}
	g_err[n] = '\0';
	fputs(g_err, stderr);
	return g_err;
}

/* The open of a link on the cable `key` with `spec`, its stderr kept: the open's result */
static int open_said(const char *spec, const char *key, const char **err)
{
	struct tbk *k;
	double ms;
	int rc;

	err_begin();
	rc = open_link_at(spec, key, NULL, NULL, &k, &ms);
	*err = err_end();
	if (k)
		k->l.ops->close(&k->l);
	return rc;
}

/* The same on the cable KEY, in `mode` (NULL: the default, kernel-mediated) */
static int open_said_in(const char *spec, const char *mode, const char **err)
{
	struct tbk *k;
	double ms;
	int rc;

	err_begin();
	rc = open_link_at(spec, KEY, mode, NULL, &k, &ms);
	*err = err_end();
	if (k)
		k->l.ops->close(&k->l);
	return rc;
}

/* The link's calls, as the backend makes them (a burst's space, a single frame, a poll), until the lane is had, the
 * link is given up, or `limit_ms` passes: 0 had, -1 given up, 1 still waiting. *calm 1 when, while waiting, every call
 * answered as a link without its lane must and nothing of the lane was asked of the extension. */
static int drive(struct tbk *k, double limit_ms, int *calm)
{
	double t0 = now_ms();
	uint8_t frame[64] = { 0x5a };

	*calm = 1;
	for (;;) {
		const uint8_t *d = NULL;
		uint32_t len = 0;
		size_t cap = 0;
		int maps = F.maps, sends = F.sends, posts = F.posts;
		uint8_t *b = k->l.ops->tx_get(&k->l, &cap);
		int c = k->l.ops->tx_ctl(&k->l, frame, sizeof(frame));
		int r = k->l.ops->rx_next(&k->l, &d, &len);

		if (k->pend4 == TBK_PEND_NONE)
			return 0;
		if (k->pend4 == TBK_PEND_DEAD) {
			/* the round that gave it up answered by turns, whichever call made the last claim: the next round
			 * answers the link gone throughout */
			b = k->l.ops->tx_get(&k->l, &cap);
			c = k->l.ops->tx_ctl(&k->l, frame, sizeof(frame));
			r = k->l.ops->rx_next(&k->l, &d, &len);
			if (r != -ENOLINK || c != -ENOLINK || b)
				*calm = 0;
			return -1;
		}
		if (b || c != -EAGAIN || r != 0 || F.maps != maps || F.sends != sends || F.posts != posts)
			*calm = 0;
		if (now_ms() - t0 > limit_ms)
			return 1;
	}
}

/* A link given up without its lane, called again and again as a striped link does: every call answers without a lane,
 * asks nothing of the extension, and touches none of the lane's maps (an unmapped one would crash the test). 1 when all
 * did. */
static int given_up_calls(struct tbk *k)
{
	static alignas(16384) uint8_t mem[16384];
	int claims = F.claims, maps = F.maps, sends = F.sends, posts = F.posts, others = F.others, ok = 1;
	uint8_t frame[64] = { 0 };

	for (int n = 0; n < 200; n++) {
		const uint8_t *d = NULL;
		uint32_t len = 0;
		size_t cap = 0;
		uint64_t mark = 0;

		ok &= !k->l.ops->tx_get(&k->l, &cap);
		ok &= k->l.ops->tx_ctl(&k->l, frame, sizeof(frame)) == -ENOLINK;
		ok &= k->l.ops->rx_next(&k->l, &d, &len) == -ENOLINK;
		ok &= k->l.ops->tx_put(&k->l, NULL, 64) == -EIO;
		k->l.ops->tx_want(&k->l, 3 * RDMANY_LINK_FRAME);
		ok &= k->l.ops->mem_reg(&k->l, 1, mem, sizeof(mem)) == -EIO;
		ok &= k->l.ops->mem_unreg(&k->l, 1, mem, sizeof(mem)) == -ENOENT;
		ok &= k->l.ops->tx_raw(&k->l, mem, 64, &mark) == -ENOENT;
		ok &= k->l.ops->tx_done(&k->l, 1) == -EIO;
		k->l.ops->rx_place(&k->l, mem, 2);
		k->l.ops->rx_place(&k->l, NULL, 0);
	}
	return ok && F.claims == claims && F.maps == maps && F.sends == sends && F.posts == posts && F.others == others;
}

/* Claims never closer than 2 ms apart (a little less, for the clock's rounding), the first one at the open; the last
 * one may be closer, a try made at the bound whatever the time since the one before. */
static int spaced(void)
{
	for (int i = 1; i < F.claims - 1 && i < 64; i++)
		if (F.claim_ms[i] - F.claim_ms[i - 1] < 1.9)
			return 0;
	return 1;
}

static void t_open_at_once(void)
{
	struct tbk *k;
	double ms;
	int rc, calm;

	printf("-- kernel mode, a lane at the claim: the open takes it at once\n");
	f_reset();
	F.frames_done = 3;
	rc = open_link(NULL, NULL, &k, &ms);
	CHECK(rc == 0 && k, "the open succeeds (%d)", rc);
	if (!k)
		return;
	CHECK(k->pend4 == TBK_PEND_NONE && F.claims == 1 && F.maps >= 3, "the lane at the open: one claim, the maps (%d, %d)",
	      F.claims, F.maps);
	CHECK(k->l.rx_window == 255 - 8 && k->sub == 3 && k->sub_open == 3, "window %u, counts from tx_frames_done (%llu)",
	      k->l.rx_window, (unsigned long long)k->sub);
	CHECK(drive(k, 50, &calm) == 0, "its calls run on the lane");
	k->l.ops->close(&k->l);
	CHECK(F.closes == 1, "closed");
}

/* Kernel mode starts reading the extension's receive log where it stands after the claim and the maps (tbk4_lane's
 * rd), not at entry 0: on a fresh lane, frames the extension logged during the claim are never handed out nor counted;
 * on an adopted lane its previous owner's entries are skipped by design. RDMANY_DEBUG says where reading starts, how
 * many entries lie before it, and which lane it was; nothing is said without it. The skip itself is pinned here as it
 * is today: reading from entry 0 waits until after the 0.2 release (a review first), and this case changes with it. */
static void t_claim_logged(void)
{
	const uint8_t *d = NULL;
	const char *err;
	struct tbk *k;
	uint32_t len = 0;
	double ms;
	int rc, got = 0;

	printf("-- kernel mode, frames logged during the claim: where reading starts, said under RDMANY_DEBUG\n");
	f_reset();
	F.logged = 3;
	setenv("RDMANY_DEBUG", "1", 1);
	err_begin();
	rc = open_link("kernel", NULL, &k, &ms);
	err = err_end();
	unsetenv("RDMANY_DEBUG");
	CHECK(rc == 0 && k, "the open succeeds (%d)", rc);
	if (!k)
		return;
	CHECK(k->via4 == 1 && !k->adopted4 && k->rd == 3, "a fresh lane in kernel mode, reading from entry 3 (%llu)",
	      (unsigned long long)k->rd);
	CHECK(strstr(err, "rdmany: tb 0: kernel mode, a fresh lane: its receive log is read from entry 3; the 3 frames "
		      "logged before it, during the claim, are skipped (never handed out, never counted)\n") != NULL,
	      "RDMANY_DEBUG says it: entry 3, the 3 frames skipped, a fresh lane");
	for (int i = 0; i < 100 && (got = k->l.ops->rx_next(&k->l, &d, &len)) == 0; i++)
		;
	CHECK(got == 0 && k->rd == 3, "none of the three is handed out (%d)", got);
	k->l.ops->close(&k->l);

	f_reset();
	F.logged = 3;
	err_begin();
	rc = open_link("kernel", NULL, &k, &ms);
	err = err_end();
	CHECK(rc == 0 && k && k->rd == 3 && !strstr(err, "receive log is read from"), "without RDMANY_DEBUG: nothing said (%d)",
	      rc);
	if (k)
		k->l.ops->close(&k->l);

	f_reset();
	setenv("RDMANY_DEBUG", "1", 1);
	err_begin();
	rc = open_link("kernel", NULL, &k, &ms);
	err = err_end();
	unsetenv("RDMANY_DEBUG");
	CHECK(rc == 0 && k && k->rd == 0 && strstr(err, "rdmany: tb 0: kernel mode, a fresh lane: its receive log is read from "
		      "entry 0; 0 frames logged before it, during the claim, are skipped (never handed out, never counted)\n"),
	      "nothing logged during the claim: entry 0, none skipped (%d)", rc);
	if (k)
		k->l.ops->close(&k->l);

	f_reset();
	F.result = RTBM_CLAIM_ADOPTED;
	F.logged = 40;
	F.sunk = 5;
	setenv("RDMANY_DEBUG", "1", 1);
	err_begin();
	rc = open_link("kernel", NULL, &k, &ms);
	err = err_end();
	unsetenv("RDMANY_DEBUG");
	CHECK(rc == 0 && k && k->adopted4 && k->rd == 40, "an adopted lane in kernel mode, reading from entry 40 (%d)", rc);
	CHECK(strstr(err, "rdmany: tb 0: kernel mode, an adopted lane: its receive log is read from entry 40, where it stood "
		      "at the claim; the 40 entries before it are its previous owner's and are skipped (how many of them it "
		      "left unread is not known here); 5 frames were given back unread while the lane was parked\n") != NULL,
	      "RDMANY_DEBUG says it: entry 40, the 40 entries before it its previous owner's, an adopted lane, 5 sunk");
	if (k)
		k->l.ops->close(&k->l);
}

static void t_kmed_busy_then_adopted(void)
{
	struct tbk *k;
	double ms, t0;
	int rc, calm, sends;
	uint8_t frame[64] = { 1 };

	printf("-- kernel mode, the claim busy five times, then an adopted lane\n");
	f_reset();
	F.busy = 5;
	F.result = RTBM_CLAIM_ADOPTED;
	F.frames_done = 7;
	rc = open_link(NULL, NULL, &k, &ms);
	CHECK(rc == 0 && k, "the open succeeds at once, without its lane (%d, %.1f ms)", rc, ms);
	if (!k)
		return;
	CHECK(ms < 50 && F.claims == 1 && F.maps == 0 && k->pend4 == TBK_PEND_WAIT, "one claim, no map, waiting (%d, %d)",
	      F.claims, F.maps);
	CHECK(k->l.rx_window == 255 - 8 && (k->l.caps & RDMANY_LINK_CAP_R2) && k->l.rx_poll_every == TBK_POLL_EVERY,
	      "the link says its window (%u) and capabilities from the claim's geometry", k->l.rx_window);
	t0 = now_ms();
	rc = drive(k, 1000, &calm);
	CHECK(rc == 0, "the lane is had at the sixth claim (%d claims, %.1f ms)", F.claims, now_ms() - t0);
	CHECK(calm, "meanwhile no space, a frame refused for now, nothing received, nothing asked of the lane");
	CHECK(F.claims == 6 && spaced(), "the claims 2 ms apart at least");
	CHECK(F.maps >= 3 && k->adopted4 && k->via4 == 1, "the lane's maps, adopted, kernel mode");
	CHECK(k->sub_open == 7 && k->done == 7 && k->sub >= 7, "counts from tx_frames_done read at the lane (%llu)",
	      (unsigned long long)k->sub_open);
	CHECK(k->l.rx_window == 255 - 8, "the window said at the open stands (%u)", k->l.rx_window);
	sends = F.sends;
	CHECK(k->l.ops->tx_ctl(&k->l, frame, sizeof(frame)) == 0 && F.sends == sends + 1, "a frame goes (SEND)");
	k->l.ops->close(&k->l);
	CHECK(F.closes == 1, "closed");
}

static void t_ring_busy_then_adopted_short(void)
{
	struct tbk *k;
	double ms;
	int rc, calm, reg;
	static alignas(16384) uint8_t mem[16384];

	printf("-- ring mode, the claim busy three times, then an adopted lane whose receive ring is 10 short\n");
	f_reset();
	F.busy = 3;
	F.result = RTBM_CLAIM_ADOPTED;
	F.rx_given = 255 - 10;
	rc = open_link("ring", NULL, &k, &ms);
	CHECK(rc == 0 && k, "the open succeeds at once, without its lane (%d, %.1f ms)", rc, ms);
	if (!k)
		return;
	CHECK(k->l.rx_window == 255 - 8 && (k->l.caps & RDMANY_LINK_CAP_RAW) && (k->l.caps & RDMANY_LINK_CAP_HWFC) && k->l.rx_ahead,
	      "ring mode's window (%u) and capabilities from the geometry", k->l.rx_window);
	reg = k->l.ops->mem_reg(&k->l, 1, mem, sizeof(mem));
	CHECK(reg == -EAGAIN, "a registration answers not now (%d)", reg);
	rc = drive(k, 1000, &calm);
	CHECK(rc == 0 && calm && F.claims == 4 && spaced(), "the lane at the fourth claim, nothing before (%d claims)",
	      F.claims);
	CHECK(k->via4 == 2 && k->rx_slots == 255 && F.post_rx == 10, "quiet stage, the ring topped up to 255 (%u; %d posted)",
	      k->rx_slots, F.post_rx);
	CHECK(k->l.rx_window == 255 - 8, "the window said stands (%u)", k->l.rx_window);
	k->l.ops->close(&k->l);
}

static void t_ring_busy_then_fresh(void)
{
	struct tbk *k;
	double ms;
	int rc, calm;

	printf("-- ring mode, the claim busy twice, then a fresh lane (the parked one was torn down)\n");
	f_reset();
	F.busy = 2;
	rc = open_link("ring", NULL, &k, &ms);
	CHECK(rc == 0 && k, "the open succeeds (%d)", rc);
	if (!k)
		return;
	rc = drive(k, 1000, &calm);
	CHECK(rc == 0 && calm && !k->adopted4 && k->rx_slots == 255 && F.post_rx == 0, "a fresh lane, nothing topped up");
	k->l.ops->close(&k->l);
}

static void t_bound(const char *mode)
{
	struct tbk *k;
	double ms, t0, took;
	int rc, calm;

	printf("-- %s mode, the claim busy for ever, RDMANY_TB_ADOPT_WAIT_MS=60\n", mode ? mode : "kernel");
	f_reset();
	F.busy = -1;
	rc = open_link(mode, "60", &k, &ms);
	CHECK(rc == 0 && k, "the open succeeds (%d)", rc);
	if (!k)
		return;
	t0 = now_ms();
	rc = drive(k, 2000, &calm);
	took = now_ms() - t0;
	CHECK(rc == -1 && calm, "the link is given up: -ENOLINK (%d)", rc);
	CHECK(took >= 50 && took < 500, "at the bound (%.1f ms after the open's return)", took);
	CHECK(F.claims <= 60 / 2 + 3 && spaced(), "a claim every 2 ms at most (%d)", F.claims);
	CHECK(given_up_calls(k), "every later call answers without a lane, no further claim, nothing touched");
	CHECK(F.maps == 0 && F.sends == 0 && F.posts == 0, "nothing of a lane was ever asked");
	k->l.ops->close(&k->l);
	CHECK(F.closes == 1 && F.unmaps == 0 && F.keeps == 0, "the close releases nothing");
}

static void t_no_wait(void)
{
	struct tbk *k;
	double ms;
	int rc;

	printf("-- the claim busy, RDMANY_TB_ADOPT_WAIT_MS=0\n");
	f_reset();
	F.busy = -1;
	rc = open_link(NULL, "0", &k, &ms);
	CHECK(rc == -EBUSY && !k && F.claims == 1 && F.closes == 1 && ms < 50, "the open fails at once, EBUSY (%d, %.1f ms)",
	      rc, ms);
}

static void t_other_answer(void)
{
	struct tbk *k;
	double ms;
	int rc, calm;

	const char *err;

	printf("-- the claim busy, then answered ExclusiveAccess (the hops taken by another process)\n");
	f_reset();
	F.busy = -1;
	F.other = kIOReturnExclusiveAccess;
	F.other_at = 4;
	F.ch[0].flags = RTBM_INFO_OWNER_OTHER;
	F.ch[0].state = RTBM_ST_QUIET;
	rdmany_link_tb_macos_name(KEY, 1, "rdma_en3");
	rc = open_link(NULL, NULL, &k, &ms);
	CHECK(rc == 0 && k, "the open succeeds (%d)", rc);
	if (!k)
		return;
	err_begin();
	rc = drive(k, 1000, &calm);
	err = err_end();
	CHECK(rc == -1 && calm && F.claims == 4, "given up at the answer (%d claims)", F.claims);
	CHECK(!strcmp(err, "rdmany: rdma_en3: " HELD "\n" "rdmany: tb 0: the link is given up\n"),
	      "the claim made again says the plain sentence of a cable held by another process, naming the device, then that "
	      "the link is given up");
	CHECK(given_up_calls(k), "every later call answers without a lane");
	k->l.ops->close(&k->l);
}

static void t_close_waiting(void)
{
	struct tbk *k;
	double ms;
	int rc, calm;

	printf("-- closed while waiting (RDMANY_TB_KEEP=1)\n");
	f_reset();
	F.busy = -1;
	setenv("RDMANY_TB_KEEP", "1", 1);
	rc = open_link(NULL, NULL, &k, &ms);
	unsetenv("RDMANY_TB_KEEP");
	CHECK(rc == 0 && k, "the open succeeds (%d)", rc);
	if (!k)
		return;
	CHECK(drive(k, 20, &calm) == 1 && calm, "waiting");
	k->l.ops->close(&k->l);
	CHECK(F.closes == 1 && F.unmaps == 0 && F.keeps == 0 && F.others == 0, "the close releases nothing, asks nothing");
}

static void t_service_gone(void)
{
	struct tbk *k;
	double ms;
	int rc, calm, claims;

	printf("-- the link's service ends while waiting\n");
	f_reset();
	F.busy = -1;
	rc = open_link(NULL, NULL, &k, &ms);
	CHECK(rc == 0 && k && F.cb, "the open succeeds (%d)", rc);
	if (!k || !F.cb)
		return;
	CHECK(drive(k, 10, &calm) == 1, "waiting");
	claims = F.claims;
	F.cb(F.cb_ref, 5, kIOMessageServiceIsTerminated, NULL);
	CHECK(drive(k, 100, &calm) == -1 && calm && F.claims == claims, "given up at the next call, no further claim");
	CHECK(given_up_calls(k), "every later call answers without a lane");
	k->l.ops->close(&k->l);
}

/* The frames an earlier owner left pending, as they stand in the transmit buffer the extension would hand over with the
 * lane: two frames of a pattern no case writes. The library refuses such a lane before it maps anything; were it taken,
 * the new owner's map of the transmit buffer would show them (H4 in the extension: its slots can be neither zeroed while
 * the controller reads them nor handed to the next owner's maps). */
#define EARLIER_BYTE    0xE7
#define ADOPT_REFUSED   "CLAIM answered an adopted lane with 2 transmit frames of its previous owner pending, which " \
			"interface 4 never does: not used"

static void earlier_frames(int on)
{
	memset(f_tx, on ? EARLIER_BYTE : 0, 2 * RTBM_FRAME);
}

static int earlier_frames_shown(void)
{
	for (size_t i = 0; i < 2 * RTBM_FRAME; i++)
		if (f_tx[i] == EARLIER_BYTE)
			return 1;
	return 0;
}

static void t_adopted_pending(void)
{
	struct tbk *k;
	const char *err;
	double ms;
	int rc, calm;

	printf("-- an adopted lane answered with frames pending (never from interface 4, but from 0.4.2 and older)\n");
	f_reset();
	earlier_frames(1);
	F.result = RTBM_CLAIM_ADOPTED;
	F.tx_pending = 2;
	err_begin();
	rc = open_link(NULL, NULL, &k, &ms);
	err = err_end();
	CHECK(rc == -EPROTO && !k && F.closes == 1, "at the open: refused (%d)", rc);
	CHECK(strstr(err, ADOPT_REFUSED) != NULL, "at the open: the refusal's line");
	CHECK(!(F.tx_maps && earlier_frames_shown()), "at the open: no frame of an earlier owner in a transmit map the new "
	      "owner holds (%d maps of it)", F.tx_maps);
	if (k)
		k->l.ops->close(&k->l);
	f_reset();
	earlier_frames(1);
	F.busy = 1;
	F.result = RTBM_CLAIM_ADOPTED;
	F.tx_pending = 2;
	err_begin();
	rc = open_link(NULL, NULL, &k, &ms);
	CHECK(rc == 0 && k, "after a busy claim: the open succeeds (%d)", rc);
	if (!k) {
		err_end();
		earlier_frames(0);
		return;
	}
	CHECK(drive(k, 1000, &calm) == -1 && calm, "and the link is given up at the lane");
	err = err_end();
	CHECK(strstr(err, ADOPT_REFUSED) != NULL, "after a busy claim: the refusal's line");
	CHECK(!(F.tx_maps && earlier_frames_shown()), "after a busy claim: no frame of an earlier owner in a transmit map "
	      "the new owner holds (%d maps of it)", F.tx_maps);
	CHECK(given_up_calls(k), "every later call answers without a lane");
	k->l.ops->close(&k->l);
	earlier_frames(0);
}

static void t_smaller_lane(void)
{
	struct tbk *k;
	double ms;
	int rc, calm;

	printf("-- kernel mode, the lane's receive commands fewer than the geometry gives\n");
	f_reset();
	F.rx_slots = 100;
	rc = open_link(NULL, NULL, &k, &ms);
	CHECK(rc == 0 && k && k->l.rx_window == 92, "at the open: the window from the lane (%u)", k ? k->l.rx_window : 0);
	if (k)
		k->l.ops->close(&k->l);
	f_reset();
	F.busy = 1;
	F.rx_slots = 100;
	rc = open_link(NULL, NULL, &k, &ms);
	CHECK(rc == 0 && k, "after a busy claim: the open succeeds (%d)", rc);
	if (!k)
		return;
	CHECK(drive(k, 1000, &calm) == -1 && calm, "and the lane is refused: smaller than the window said");
	CHECK(given_up_calls(k), "every later call answers without a lane, though its maps were made");
	k->l.ops->close(&k->l);
}

/* The lane of the cable's first service is another client's (INFO right after the refusal says so): another process
 * holds the cable. One line, the Linux link's sentence, naming the device the provider gave the cable; the extension's
 * code only under RDMANY_DEBUG; a cable the provider never named is named by its position. */
static void t_busy_holder(void)
{
	const char *err;
	int rc;

	printf("-- the claim refused: another process holds the lane (INFO: another client owns it)\n");
	f_reset();
	F.ch[0].taken = 1;
	F.ch[0].flags = RTBM_INFO_OWNER_OTHER;
	F.ch[0].state = RTBM_ST_HEARD;
	rdmany_link_tb_macos_name(KEY, 1, "rdma_en3");
	rc = open_said("0", KEY, &err);
	CHECK(rc == -EBUSY && F.claims == 1 && F.closes == 1, "the open fails, EBUSY (%d), the service closed", rc);
	CHECK(!strcmp(err, "rdmany: rdma_en3: " HELD "\n"),
	      "the refusal says the plain sentence of a cable held by another process, alone, naming the device");
	f_reset();
	F.ch[0].taken = 1;
	F.ch[0].flags = RTBM_INFO_OWNER_OTHER;
	F.ch[0].state = RTBM_ST_HEARD;
	setenv("RDMANY_DEBUG", "1", 1);
	rc = open_said("0", KEY, &err);
	unsetenv("RDMANY_DEBUG");
	CHECK(rc == -EBUSY && strstr(err, "rdmany: rdma_en3: " HELD "\n") && strstr(err, "rdmany: tb 0: CLAIM: 0x"),
	      "under RDMANY_DEBUG: the same sentence, and the extension's code beside it");
	f_reset();
	F.ch[0].taken = 1;
	F.ch[0].flags = RTBM_INFO_OWNER_OTHER;
	rc = open_said("0", KEY_UNNAMED, &err);
	CHECK(rc == -EBUSY && !strcmp(err, "rdmany: cable 0: " HELD "\n"),
	      "a cable the provider never named: the same sentence, the cable named by its position");
	rdmany_link_tb_macos_name(KEY, 2, "rdma_en5");
	f_reset();
	F.ch[0].taken = 1;
	F.ch[0].flags = RTBM_INFO_OWNER_OTHER;
	rc = open_said("0", KEY, &err);
	CHECK(rc == -EBUSY && !strcmp(err, "rdmany: rdma_en3: " HELD "\n"),
	      "the name of the cable's other end (a cable from a Mac to itself) is not this end's");
}

/* Nobody owns the lane and one is parked there, under another geometry or mode than the claim's: its own line by what
 * INFO says of it (frames pending; kept by root's policy; a sink with nothing pending), never the sentence of a holder;
 * and when INFO says neither (the holder left meanwhile), the line that names both causes. */
static void t_busy_parked(void)
{
	static const struct {
		uint32_t state, pending, claim_flags;
		const char *line, *what;
	} c[] = {
		{ RTBM_ST_PARKED, 3, 0, PARKED_FRAMES, "parked with 3 transmit frames pending: the parked lane's line" },
		{ RTBM_ST_PARKED, 2, RTBM_CLAIM_KEEP, PARKED_FRAMES, "kept and 2 frames pending: the same line (the bound tears it down)" },
		{ RTBM_ST_PARKED, 0, RTBM_CLAIM_KEEP, PARKED_KEPT, "kept, nothing pending: root's teardown, its exact command" },
		{ RTBM_ST_PARKED, 0, 0, PARKED_SINK, "parked, nothing pending, not kept: the extension frees it" },
		{ RTBM_ST_STOPPED, 0, 0, TAKEN, "INFO says neither owner nor parked lane: both causes" },
	};
	char want[1024];
	const char *err;
	int rc;

	printf("-- the claim refused: a lane an earlier process left parked there (another geometry or mode)\n");
	rdmany_link_tb_macos_name(KEY, 1, "rdma_en3");
	for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		f_reset();
		F.ch[0].taken = 1;
		F.ch[0].state = c[i].state;
		F.ch[0].pending = c[i].pending;
		F.ch[0].claim_flags = c[i].claim_flags;
		rc = open_said("0", KEY, &err);
		snprintf(want, sizeof(want), "rdmany: rdma_en3: %s\n", c[i].line);
		CHECK(rc == -EBUSY && !strcmp(err, want) && !strstr(err, HELD), "%s, alone, naming the device", c[i].what);
	}
}

/* A named ring pair ("0@11", the stripe's second lane): the cable's first service is this process's first lane's
 * (another client, as the extension sees it), so the claim goes to the second service, whose refusal is said by its
 * cause too: another process (the sentence), a lane parked there with frames, or this process's own other link (which
 * is no other process's). */
static void t_busy_second_channel(void)
{
	struct tbk own;
	const char *err;
	int rc;

	printf("-- a named ring pair, the cable's first ring pair this process's: the second refused\n");
	rdmany_link_tb_macos_name(KEY, 1, "rdma_en3");
	f_reset();
	F.sibling = 1;
	F.ch[0].taken = 1;
	F.ch[0].flags = RTBM_INFO_OWNER_OTHER;
	F.ch[1].taken = 1;
	F.ch[1].flags = RTBM_INFO_OWNER_OTHER;
	F.ch[1].state = RTBM_ST_HEARD;
	rc = open_said("0@11", KEY, &err);
	CHECK(rc == -EBUSY && F.opens == 2 && F.claims == 2 && F.closes == 2, "both services opened and claimed, refused (%d)",
	      rc);
	CHECK(!strcmp(err, "rdmany: rdma_en3: " HELD "\n"),
	      "the second ring pair's refusal says the plain sentence of a cable held by another process, alone, naming the "
	      "device");
	f_reset();
	F.sibling = 1;
	F.ch[0].taken = 1;
	F.ch[0].flags = RTBM_INFO_OWNER_OTHER;
	F.ch[1].taken = 1;
	F.ch[1].state = RTBM_ST_PARKED;
	F.ch[1].pending = 4;
	rc = open_said("0@11", KEY, &err);
	CHECK(rc == -EBUSY && !strcmp(err, "rdmany: rdma_en3: " PARKED_FRAMES "\n"),
	      "a lane parked on the second ring pair with frames pending: the parked lane's line, alone");
	/* a live link of this process holds the cable's second ring pair already (a third lane asked of the cable) */
	memset(&own, 0, sizeof(own));
	own.channel = 1;
	own.l.port = 1;
	tbk_hold(&own, 0, KEY);
	f_reset();
	F.sibling = 1;
	F.ch[0].taken = 1;
	F.ch[0].flags = RTBM_INFO_OWNER_OTHER;
	F.ch[1].taken = 1;
	F.ch[1].flags = RTBM_INFO_OWNER_OTHER;
	rc = open_said("0@11", KEY, &err);
	tbk_unhold(&own);
	CHECK(rc == -EBUSY && strstr(err, "this process holds the cable's ring pair on channel 1 already") && !strstr(err, HELD),
	      "this process's own link holds it: said so, not the sentence of another process");
}

/* The extension's service refuses the open (IOServiceOpen): never a holder's (opening claims nothing), so not the
 * sentence; one plain line naming the device; the system's code only under RDMANY_DEBUG. */
static void t_attach_refused(void)
{
	const char *err;
	int rc;

	printf("-- the extension's service refuses the open (IOServiceOpen answers not permitted)\n");
	rdmany_link_tb_macos_name(KEY, 1, "rdma_en3");
	f_reset();
	F.open_fail = kIOReturnNotPermitted;
	rc = open_said("0", KEY, &err);
	CHECK(rc == -ENODEV && F.opens == 1 && F.claims == 0 && F.closes == 0, "the open fails, ENODEV (%d), nothing claimed", rc);
	CHECK(!strcmp(err, "rdmany: rdma_en3: " OPEN_REFUSED "\n"),
	      "one plain line naming the device, no code, not the sentence of a held cable");
	f_reset();
	F.open_fail = kIOReturnNotPermitted;
	setenv("RDMANY_DEBUG", "1", 1);
	rc = open_said("0", KEY, &err);
	unsetenv("RDMANY_DEBUG");
	CHECK(rc == -ENODEV && strstr(err, "rdmany: rdma_en3: " OPEN_REFUSED "\n") && strstr(err, "rdmany: tb 0: IOServiceOpen: 0x"),
	      "under RDMANY_DEBUG: the same line, and the system's code beside it");
}

/* A claim refused as not privileged or not permitted is said by what refused it (tbk4_refused), in one line naming the
 * device: the trust ceiling only where it is the cause, with the ceiling INFO gave, or the one a claim's answer carries;
 * otherwise the keep that only an administrator may ask, the group of the extension's property list, a lane left leaked,
 * or a reason this library does not know. Before, every NotPrivileged said the ceiling INFO gave and "ring mode refused",
 * the group's refusal and kernel-mediated mode included (its run that must fail: RDMANY_TEST_TB_REFUSAL_AS_CEILING=1).
 * RDMANY_TEST_TB_ADMIN says whether this process counts as an administrator, whoever runs the test. */
static void t_claim_refused(void)
{
	static const struct {
		const char *spec, *mode, *admin, *keep, *qflags;
		kern_return_t answer;           /* from the claim `at` on (0: none) */
		int at;
		uint32_t ceiling, claim_ceiling, state;
		int taken0, rc, claims;
		const char *line;               /* after "rdmany: rdma_en3: ", or a whole line (beginning "rdmany: ") */
		const char *what;
	} c[] = {
		{ "0", "ring", "0", NULL, NULL, kIOReturnNotPrivileged, 1, 2, 2, RTBM_ST_NONE, 0, -EPERM, 1, REFUSED_GROUP,
		  "ring mode, not privileged, the ceiling 2: says the group's refusal, not the trust ceiling" },
		{ "0", NULL, "0", NULL, NULL, kIOReturnNotPrivileged, 1, 2, 2, RTBM_ST_NONE, 0, -EPERM, 1, REFUSED_GROUP,
		  "kernel-mediated mode, not privileged: says the group's refusal, not the trust ceiling" },
		{ "0", NULL, "0", NULL, NULL, kIOReturnNotPrivileged, 1, 0, 0, RTBM_ST_NONE, 0, -EPERM, 1, REFUSED_GROUP,
		  "kernel-mediated mode at the ceiling 0, which it does not need: says the group's refusal, not the trust ceiling" },
		{ "0@11", "ring", "0", NULL, NULL, kIOReturnNotPrivileged, 2, 2, 2, RTBM_ST_NONE, 1, -EPERM, 2, REFUSED_GROUP,
		  "the cable's second ring pair, not privileged: says the group's refusal, not the trust ceiling" },
		{ "0", NULL, "0", "1", NULL, kIOReturnNotPrivileged, 1, 2, 2, RTBM_ST_NONE, 0, -EPERM, 1, REFUSED_KEEP,
		  "RDMANY_TB_KEEP=1 from a process that is not an administrator: says the keep's refusal" },
		{ "0", NULL, "0", NULL, "6", kIOReturnNotPrivileged, 1, 1, 1, RTBM_ST_NONE, 0, -EPERM, 1, REFUSED_QFLAGS,
		  "kernel-mediated mode, RDMANY_TB_QFLAGS=6, the ceiling 1: the ceiling is the cause, named with INFO's 1" },
		{ "0", "ring", "1", NULL, NULL, kIOReturnNotPrivileged, 1, 2, 2, RTBM_ST_NONE, 0, -EPERM, 1, REFUSED_ADMIN,
		  "an administrator, not privileged all the same: a reason this library does not know, not the trust ceiling" },
		{ "0", NULL, "0", NULL, NULL, kIOReturnNotPermitted, 1, 2, 2, RTBM_ST_LEAKED, 0, -ENODEV, 1, REFUSED_LEAKED,
		  "not permitted, INFO's state leaked: says the leaked lane" },
		{ "0", NULL, "0", NULL, NULL, kIOReturnNotPermitted, 1, 2, 2, RTBM_ST_NONE, 0, -ENODEV, 1, REFUSED_PERM,
		  "not permitted otherwise: its causes, not the trust ceiling" },
		{ "0", "ring", "0", NULL, NULL, 0, 0, 1, 1, RTBM_ST_NONE, 0, -EPERM, 0, CEILING_1,
		  "ring mode, INFO's ceiling 1: refused before any claim, the ceiling INFO gave named" },
		{ "0", "ring", "0", NULL, NULL, 0, 0, 2, 1, RTBM_ST_NONE, 0, -EPERM, 1, CEILING_1,
		  "ring mode, a claim whose answer carries the ceiling 1: the ceiling the claim's answer carries named" },
	};
	char want[1024];
	const char *err;
	int rc;

	printf("-- the claim refused as not privileged or not permitted: said by what refused it\n");
	rdmany_link_tb_macos_name(KEY, 1, "rdma_en3");
	for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		f_reset();
		F.other = c[i].answer;
		F.other_at = c[i].at;
		F.ceiling = c[i].ceiling;
		F.claim_ceiling = c[i].claim_ceiling;
		F.ch[0].state = F.ch[1].state = c[i].state;
		F.ch[0].taken = c[i].taken0;
		F.sibling = c[i].taken0;
		setenv("RDMANY_TEST_TB_ADMIN", c[i].admin, 1);
		if (c[i].keep)
			setenv("RDMANY_TB_KEEP", c[i].keep, 1);
		if (c[i].qflags)
			setenv("RDMANY_TB_QFLAGS", c[i].qflags, 1);
		rc = open_said_in(c[i].spec, c[i].mode, &err);
		unsetenv("RDMANY_TB_KEEP");
		unsetenv("RDMANY_TB_QFLAGS");
		if (!strncmp(c[i].line, "rdmany: ", sizeof("rdmany: ") - 1))
			snprintf(want, sizeof(want), "%s", c[i].line);
		else
			snprintf(want, sizeof(want), "rdmany: rdma_en3: %s\n", c[i].line);
		CHECK(rc == c[i].rc && F.claims == c[i].claims && !strcmp(err, want),
		      "%s, alone (%d, %d claims)", c[i].what, rc, F.claims);
	}
	/* under RDMANY_DEBUG the extension's code beside the line */
	f_reset();
	F.other = kIOReturnNotPrivileged;
	F.other_at = 1;
	setenv("RDMANY_TEST_TB_ADMIN", "0", 1);
	setenv("RDMANY_DEBUG", "1", 1);
	rc = open_said_in("0", NULL, &err);
	unsetenv("RDMANY_DEBUG");
	CHECK(rc == -EPERM && strstr(err, "rdmany: rdma_en3: " REFUSED_GROUP "\n") && strstr(err, "rdmany: tb 0: CLAIM: 0x"),
	      "under RDMANY_DEBUG: the same line, and the extension's code beside it");
	unsetenv("RDMANY_TEST_TB_ADMIN");
}

static void t_bound_kernel(void)
{
	t_bound("kernel");
}

static void t_bound_ring(void)
{
	t_bound("ring");
}

static const struct {
	const char *name;
	void (*fn)(void);
} g_cases[] = {
	{ "open-at-once", t_open_at_once },
	{ "kmed-busy-adopted", t_kmed_busy_then_adopted },
	{ "ring-busy-adopted-short", t_ring_busy_then_adopted_short },
	{ "ring-busy-fresh", t_ring_busy_then_fresh },
	{ "bound-kernel", t_bound_kernel },
	{ "bound-ring", t_bound_ring },
	{ "no-wait", t_no_wait },
	{ "other-answer", t_other_answer },
	{ "close-waiting", t_close_waiting },
	{ "service-gone", t_service_gone },
	{ "adopted-pending", t_adopted_pending },
	{ "smaller-lane", t_smaller_lane },
	{ "claim-logged", t_claim_logged },
	{ "busy-holder", t_busy_holder },
	{ "busy-parked", t_busy_parked },
	{ "busy-second-channel", t_busy_second_channel },
	{ "attach-refused", t_attach_refused },
	{ "claim-refused", t_claim_refused },
};

static void run_case(int i)
{
	int before = fails;

	g_cases[i].fn();
	printf("%s %s\n", g_cases[i].name, fails == before ? "ok" : "FAILED");
}

int main(int argc, char **argv)
{
	int n = (int)(sizeof(g_cases) / sizeof(g_cases[0]));

	setvbuf(stdout, NULL, _IONBF, 0);
	unsetenv("RDMANY_DEBUG");
	unsetenv("RDMANY_TB_QOS");
	unsetenv("RDMANY_TB_RING");
	pthread_once(&tbq_once, tbq_setup);     /* as tbk_open does */
	if (argc < 2) {
		for (int i = 0; i < n; i++)
			run_case(i);
	}
	for (int a = 1; a < argc; a++) {
		int i = 0;

		while (i < n && strcmp(g_cases[i].name, argv[a]))
			i++;
		if (i == n) {
			printf("test_kext_claim: no case %s\n", argv[a]);
			return 2;
		}
		run_case(i);
	}
	printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
	return fails ? 1 : 0;
}
