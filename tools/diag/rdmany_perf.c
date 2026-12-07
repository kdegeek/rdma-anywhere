// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * rdmany_perf - latency and throughput of two-sided send/receive over verbs.
 *
 *   rdmany_perf lat [options] [server-address]    ping-pong, like ib_send_lat -c UC
 *   rdmany_perf bw  [options] [server-address]    streaming, like ib_send_bw -c UC
 *
 * Without a server address the process is the server. The two processes
 * exchange queue pair numbers and identifiers over one TCP connection, as
 * JACCL does over its side channel, then use exactly JACCL's verbs calls:
 * unreliable-connection queue pair, receives posted first, signaled
 * IBV_WR_SEND, busy ibv_poll_cq. The source uses nothing outside
 * <infiniband/verbs.h>, so it also builds against another verbs library.
 *
 * Options:
 *   -d NAME    verbs device (default: the first one)
 *   -p PORT    TCP port of the control connection (default 18515)
 *   -a ADDR    the listening side binds to ADDR; -A: to every interface. By
 *              default it binds to its device's designated address (an IPv4
 *              address of this host in GID 1 to 3, as the connection manager
 *              finds it), else to 127.0.0.1
 *   -s LIST    message sizes in bytes, comma separated
 *   -n N       iterations per size (default 10000; 1000 above 64 KiB)
 *   -w N       warm-up iterations (default 200)
 *   -D N       bw: sends in flight (default 16)
 *   -c CPU     pin the process to this processor
 *   -R         swap the test roles: the process that connects (the TCP
 *              client) becomes the receiver of bw and the echoing side of lat.
 *              For a host that cannot accept an incoming connection.
 *   -v         lat: check every payload word (it carries the message number)
 *   -r FILE    write every sample to FILE ("test size index ns")
 *   -g USEC    lat, client: busy wait of USEC before each ping (the path idles,
 *              the processor does not); -G USEC: sleep instead. An entry
 *              SIZE@USEC of -s has its own busy wait. RDMANY_PERF_GAP_POLL=1:
 *              the busy wait polls the completion queue
 *   RDMANY_PERF_QOS (macOS)  the polling thread's class: user-interactive by
 *              default; background; leave: none set, the thread keeps the
 *              system's choice (and the library's RDMANY_TB_QOS decides).
 *              Said in the line "I qos="
 *
 *   rdmany_perf x [options] server-address    experiments on the sending side
 *              against a "rdmany_perf lat" server, which only echoes 8-byte pings.
 *              Needs this project's library (it stores through the window
 *              behind the library's back, into the upper half of the peer's
 *              bounce arena). -x LIST chooses among base,gap,fence,copy,threads
 *              (default all); -n scales the iteration counts (percent).
 *
 * The listening side takes one test, from the first client whose parameters
 * are in range (params_bad: every field checked before any is used); a client
 * refused is told nothing, its connection closed, and the next one is awaited.
 *
 * lat prints the one-way latency, half the round trip of a ping and its pong.
 * bw prints the rate seen by the receiver and the period between completions.
 * Every message carries its number in its first word; the receiver checks the
 * order and the count in both tests.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <pthread.h>
#include <stdatomic.h>

#include <infiniband/verbs.h>

/* RDMANY_PERF_METAL=1 (macOS, rdmany_perf_metal build): a Metal buffer made over the
 * receive area before the run, read by the GPU after it (bench/rdmany_metal.m). */
extern int rdmany_debug_qp_area(struct ibv_qp *qp, void **area, size_t *area_len, uint64_t *bus) __attribute__((weak));
extern void *rdmany_metal_wrap(void *va, size_t len) __attribute__((weak));
extern int rdmany_metal_check(void *handle, void *va, size_t len) __attribute__((weak));

/* this project's library only (weak: absent with another verbs library) */
extern int rdmany_debug_qp_window(struct ibv_qp *qp, void **wc_base, size_t *wc_len, size_t *peer_area_len)
	__attribute__((weak));

#if defined(__x86_64__)
#include <x86intrin.h>
#endif
#if defined(__APPLE__)
#include <mach/mach_time.h>
#include <pthread/qos.h>
#endif

#define MAX_SIZES 32
#define FRAME 4096u

struct dest {
	uint32_t lid, qpn, psn;
	uint8_t gid[16];
};

struct params {
	uint32_t mode;          /* 0 lat, 1 bw */
	uint32_t nsizes;
	uint32_t sizes[MAX_SIZES];
	uint32_t iters, iters_large, warm, depth, verify, reverse;
};

/* What the listening side accepts of a client's parameters (params_bad): it reads them from the network */
#define PERF_MAX_SIZE   (64u << 20)             /* a message */
#define PERF_MAX_ITERS  100000000u              /* iterations, of either kind */
#define PERF_MAX_WARM   1000000u
#define PERF_MAX_DEPTH  4096u                   /* bw: sends in flight */
#define PERF_MAX_SEND   ((uint64_t)1 << 30)     /* bw: the send area, depth x the largest message's frames */

struct result {
	uint64_t count, bytes, ns, errors;
	double p[7];            /* min p50 p90 p99 p999 max mean */
};

static double ns_per_tick = 1.0;
static FILE *rawf;
static long gap_spin_us, gap_sleep_us;     /* lat client: idle time before each ping */
static long size_gap[32];                  /* -s SIZE@USEC: a busy gap for that entry of the list, or -1 */
static double size_wake[32];               /* -s SIZE@USEC@WAKE: one poll of the library WAKE us (a fraction is fine) before the ping, or -1 */
static double wake_us = -1;
static double wake_call_ns[4096];          /* how long that poll took */
static unsigned wake_calls;

static inline uint64_t ticks(void)
{
#if defined(__x86_64__)
	unsigned aux;
	return __rdtscp(&aux);
#elif defined(__APPLE__)
	return mach_absolute_time();
#else
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC_RAW, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
#endif
}

static inline __attribute__((unused)) uint64_t mono_ns(void)   /* used on x86 only */
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC_RAW, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void calibrate(void)
{
#if defined(__x86_64__)
	uint64_t n0 = mono_ns(), t0 = ticks();
	while (mono_ns() - n0 < 50000000ull)
		;
	uint64_t n1 = mono_ns(), t1 = ticks();
	ns_per_tick = (double)(n1 - n0) / (double)(t1 - t0);
#elif defined(__APPLE__)
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	ns_per_tick = (double)tb.numer / (double)tb.denom;
	/* a polling thread belongs on a performance core; RDMANY_PERF_QOS=background
	 * keeps it on the efficiency cores instead, to compare the two; leave sets
	 * nothing (the thread keeps the system's choice, so that the library's
	 * RDMANY_TB_QOS decides, as for an application that sets none) */
	const char *qos = getenv("RDMANY_PERF_QOS");
	if (!(qos && !strcmp(qos, "leave")))
		pthread_set_qos_class_self_np(qos && !strcmp(qos, "background") ? QOS_CLASS_BACKGROUND
					      : QOS_CLASS_USER_INTERACTIVE, 0);
	printf("I qos=%s\n", qos && !strcmp(qos, "leave") ? "leave" : qos && !strcmp(qos, "background") ? "background"
	       : "user-interactive");
#endif
}

/* A killed tool leaves like an ended one: the library detaches at exit, so
 * that no window stays aimed at this process's memory. The signals that end
 * it are taken by a thread of their own (sigwait), which calls exit() as any
 * thread may. It used to be called from a signal handler: the library's walk
 * at exit then ran inside whatever the interrupted thread was doing, and a
 * lock that thread held at that moment (the cable backend's, between taking it
 * and naming its owner, or between those in the other order on release) was
 * waited for for ever: a quarter of the pairs killed under load spun at 100 %
 * after SIGTERM. Now the interrupted threads are never interrupted; they go on
 * and release their locks while the walk waits for them. A write to a peer
 * that went away fails with EPIPE (SIGPIPE ignored) and ends the tool as any
 * failed write does. */
static sigset_t stop_signals;

static void *signal_thread(void *arg)
{
	int sig = 0;

	(void)arg;
	while (sigwait(&stop_signals, &sig))
		;
	exit(128 + sig);
	return NULL;
}

/* Before any other thread exists (the library's helpers inherit the mask). */
static void signals_to_a_thread(void)
{
	pthread_t t;

	signal(SIGPIPE, SIG_IGN);
	sigemptyset(&stop_signals);
	sigaddset(&stop_signals, SIGTERM);
	sigaddset(&stop_signals, SIGINT);
	sigaddset(&stop_signals, SIGHUP);
	sigaddset(&stop_signals, SIGALRM);
	if (pthread_sigmask(SIG_BLOCK, &stop_signals, NULL) || pthread_create(&t, NULL, signal_thread, NULL)) {
		fprintf(stderr, "rdmany_perf: no thread for the signals: they end the process without the library's detach\n");
		pthread_sigmask(SIG_UNBLOCK, &stop_signals, NULL);
		return;
	}
	pthread_detach(t);
}

static void die(const char *what)
{
	fprintf(stderr, "rdmany_perf: %s: %s\n", what, strerror(errno));
	exit(1);
}

static void fail(const char *what)
{
	fprintf(stderr, "rdmany_perf: %s\n", what);
	exit(1);
}

static void xwrite(int fd, const void *buf, size_t n)
{
	const char *p = buf;
	while (n) {
		ssize_t w = write(fd, p, n);
		if (w <= 0)
			die("control connection write");
		p += w;
		n -= (size_t)w;
	}
}

static void xread(int fd, void *buf, size_t n)
{
	char *p = buf;
	while (n) {
		ssize_t r = read(fd, p, n);
		if (r <= 0)
			fail("control connection closed by the peer");
		p += r;
		n -= (size_t)r;
	}
}

static int cmp_d(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return (x > y) - (x < y);
}

static void stats(double *v, long n, double p[7])
{
	double mean = 0;
	memset(p, 0, sizeof(double) * 7);
	if (n <= 0)
		return;
	for (long i = 0; i < n; i++)
		mean += v[i];
	qsort(v, (size_t)n, sizeof(double), cmp_d);
	p[0] = v[0];
	p[1] = v[n / 2];
	p[2] = v[(long)((double)n * 0.9)];
	p[3] = v[(long)((double)n * 0.99)];
	p[4] = v[(long)((double)n * 0.999)];
	p[5] = v[n - 1];
	p[6] = mean / (double)n;
}

static void print_stats(const char *unit, const double p[7])
{
	printf(" %s: min=%.0f p50=%.0f p90=%.0f p99=%.0f p999=%.0f max=%.0f mean=%.0f", unit, p[0], p[1], p[2], p[3],
	       p[4], p[5], p[6]);
}

/* ---- verbs set-up, as JACCL does it ------------------------------------------ */

struct conn {
	struct ibv_context *ctx;
	struct ibv_pd *pd;
	struct ibv_cq *cq;
	struct ibv_qp *qp;
	struct dest local, remote;
};

static void dev_open(struct conn *c, const char *devname)
{
	int n = 0;
	struct ibv_device **list = ibv_get_device_list(&n);
	struct ibv_device *dev = NULL;

	if (!list || !n)
		fail("no verbs device");
	for (int i = 0; i < n; i++)
		if (!devname || !strcmp(devname, ibv_get_device_name(list[i]))) {
			dev = list[i];
			break;
		}
	if (!dev)
		fail("device not found");
	c->ctx = ibv_open_device(dev);
	if (!c->ctx)
		die("ibv_open_device");
	printf("I device=%s\n", ibv_get_device_name(dev));
	ibv_free_device_list(list);
}

/* RDMANY_PERF_QPT=rc: reliable connected queue pairs at both ends (default: unreliable connected). */
static int qp_reliable(void)
{
	const char *v = getenv("RDMANY_PERF_QPT");
	return v && !strcmp(v, "rc");
}

static void conn_open(struct conn *c, int depth)
{
	if (!(c->pd = ibv_alloc_pd(c->ctx)))
		die("ibv_alloc_pd");
	if (!(c->cq = ibv_create_cq(c->ctx, 4 * depth + 16, NULL, NULL, 0)))
		die("ibv_create_cq");
	struct ibv_qp_init_attr init;
	memset(&init, 0, sizeof(init));
	init.send_cq = c->cq;
	init.recv_cq = c->cq;
	init.cap.max_send_wr = (uint32_t)depth + 2;
	init.cap.max_recv_wr = 2 * (uint32_t)depth + 2;
	init.cap.max_send_sge = 1;
	init.cap.max_recv_sge = 1;
	init.qp_type = qp_reliable() ? IBV_QPT_RC : IBV_QPT_UC;
	if (!(c->qp = ibv_create_qp(c->pd, &init)))
		die("ibv_create_qp");
	if (qp_reliable())
		printf("I qp_type=rc\n");

	struct ibv_port_attr port;
	memset(&port, 0, sizeof(port));
	if (ibv_query_port(c->ctx, 1, &port))
		fail("ibv_query_port");
	union ibv_gid gid;
	int found = 0;
	for (int i = 0; i < port.gid_tbl_len && !found; i++) {
		if (ibv_query_gid(c->ctx, 1, i, &gid))
			continue;
		found = gid.raw[10] == 0xff && gid.raw[11] == 0xff;    /* the IPv4-mapped one, as JACCL picks */
		for (int b = 0; b < 10 && found; b++)
			found = gid.raw[b] == 0;
	}
	if (!found)
		fail("no IPv4-mapped GID");
	c->local.lid = port.lid;
	c->local.qpn = c->qp->qp_num;
	c->local.psn = 7;
	memcpy(c->local.gid, gid.raw, 16);
	printf("I lid=%u qpn=%u max_msg_sz=%u active_speed=%u gid=::ffff:%u.%u.%u.%u\n", port.lid, c->qp->qp_num,
	       port.max_msg_sz, port.active_speed, gid.raw[12], gid.raw[13], gid.raw[14], gid.raw[15]);
}

static void conn_connect(struct conn *c)
{
	struct ibv_qp_attr attr;

	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_INIT;
	attr.port_num = 1;
	attr.qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE;
	if (ibv_modify_qp(c->qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS))
		fail("queue pair to INIT");
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTR;
	attr.path_mtu = IBV_MTU_1024;
	attr.rq_psn = c->remote.psn;
	attr.dest_qp_num = c->remote.qpn;
	attr.ah_attr.dlid = (uint16_t)c->remote.lid;
	attr.ah_attr.port_num = 1;
	attr.ah_attr.is_global = 1;
	attr.ah_attr.grh.hop_limit = 1;
	memcpy(attr.ah_attr.grh.dgid.raw, c->remote.gid, 16);
	attr.ah_attr.grh.sgid_index = 1;
	attr.max_dest_rd_atomic = 1;
	attr.min_rnr_timer = 12;
	if (ibv_modify_qp(c->qp, &attr, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
			  (qp_reliable() ? IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER : 0)))
		fail("queue pair to RTR");
	memset(&attr, 0, sizeof(attr));
	attr.qp_state = IBV_QPS_RTS;
	attr.sq_psn = c->local.psn;
	attr.timeout = 14;
	attr.retry_cnt = 7;
	attr.rnr_retry = 7;             /* a missing receive delays the sender, for as long as it takes */
	attr.max_rd_atomic = 1;
	if (ibv_modify_qp(c->qp, &attr, IBV_QP_STATE | IBV_QP_SQ_PSN |
			  (qp_reliable() ? IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC : 0)))
		fail("queue pair to RTS");
}

static void post_recv(struct conn *c, struct ibv_mr *mr, void *buf, uint32_t len, uint64_t id)
{
	struct ibv_sge sge = { .addr = (uintptr_t)buf, .length = len, .lkey = mr->lkey };
	struct ibv_recv_wr wr = { .wr_id = id, .sg_list = &sge, .num_sge = 1 }, *bad;
	int rc = ibv_post_recv(c->qp, &wr, &bad);
	if (rc) {
		errno = rc;
		die("ibv_post_recv");
	}
}

static int post_send(struct conn *c, struct ibv_mr *mr, void *buf, uint32_t len, uint64_t id)
{
	struct ibv_sge sge = { .addr = (uintptr_t)buf, .length = len, .lkey = mr->lkey };
	struct ibv_send_wr wr, *bad;
	memset(&wr, 0, sizeof(wr));
	wr.wr_id = id;
	wr.sg_list = &sge;
	wr.num_sge = 1;
	wr.opcode = IBV_WR_SEND;
	wr.send_flags = IBV_SEND_SIGNALED;
	return ibv_post_send(c->qp, &wr, &bad);
}

#define ID_SEND 0x1000000000ull

static void check_wc(const struct ibv_wc *wc)
{
	if (wc->status != IBV_WC_SUCCESS) {
		fprintf(stderr, "rdmany_perf: completion with status %d (wr_id 0x%llx)\n", wc->status,
			(unsigned long long)wc->wr_id);
		exit(1);
	}
}

static uint32_t frame_len(uint32_t size)
{
	uint32_t len = (size + FRAME - 1) & ~(FRAME - 1);
	return len ? len : FRAME;
}

#ifdef RDMANY_TESTING
/* RDMANY_TEST_PERF_NO_NSIZES_CLAMP=1 (a testing build only, rdmany_perf_asan): params_bad takes nsizes as it comes, for
 * the run that must fail (AddressSanitizer reports the read past the 32 sizes) */
static int test_no_nsizes_clamp(void)
{
	const char *v = getenv("RDMANY_TEST_PERF_NO_NSIZES_CLAMP");

	return v && *v && atoi(v) != 0;
}
#endif

/* Why the parameters are out of range, or NULL: every field checked before any is used, at the listening side (they
 * come from the network) and at the client (its own command line, so that it is told here and not refused there) */
static const char *params_bad(const struct params *pr)
{
	uint32_t largest = 0;
	int clamp = 1;

#ifdef RDMANY_TESTING
	clamp = !test_no_nsizes_clamp();
#endif
	if (pr->mode > 1)
		return "the test is neither lat nor bw";
	if (clamp && (pr->nsizes < 1 || pr->nsizes > MAX_SIZES))
		return "the count of sizes is not 1 to 32";
	for (uint32_t i = 0; i < pr->nsizes; i++) {
		if (pr->sizes[i] > PERF_MAX_SIZE)
			return "a size is above 64 MiB";
		if (frame_len(pr->sizes[i]) > largest)
			largest = frame_len(pr->sizes[i]);
	}
	if (pr->iters < 1 || pr->iters > PERF_MAX_ITERS || pr->iters_large < 1 || pr->iters_large > PERF_MAX_ITERS)
		return "the iterations are not 1 to 100000000";
	if (pr->warm > PERF_MAX_WARM)
		return "the warm-up is above 1000000";
	if (pr->depth < 1 || pr->depth > PERF_MAX_DEPTH)
		return "the sends in flight are not 1 to 4096";
	if (pr->mode && (uint64_t)pr->depth * largest > PERF_MAX_SEND)
		return "the sends in flight times the largest size are above 1 GiB";
	if (pr->verify > 1 || pr->reverse > 1)
		return "a flag is neither 0 nor 1";
	return NULL;
}

static void fill(uint8_t *buf, uint32_t size, uint32_t number)
{
	for (uint32_t i = 0; i + 4 <= size; i += 4)
		memcpy(buf + i, &number, 4);
}

static uint64_t check(const uint8_t *buf, uint32_t size, uint32_t number, int all)
{
	uint32_t word;
	uint64_t bad = 0;
	uint32_t end = all ? size : (size < 8 ? size : 8);
	for (uint32_t i = 0; i + 4 <= end; i += 4) {
		memcpy(&word, buf + i, 4);
		bad += word != number;
	}
	return bad;
}

/* RDMANY_PERF_TOUCH=BYTES (ping-pong server): after each pong, read BYTES of the upper half
 * of this side's receive area, where the other side's `x` mode lands its raw stores: the
 * next burst then lands in memory that this core holds in its cache. */
static const volatile uint8_t *touch_p;
static size_t touch_len;
static volatile uint64_t touch_sink;

static void touch_area(void)
{
	uint64_t sum = 0;

	for (size_t i = 0; i < touch_len; i += 64)
		sum += touch_p[i];
	touch_sink += sum;
}

/* RDMANY_PERF_GAP_POLL=1: the busy gap polls the completion queue (an application that waits in its polling
 * loop) instead of only burning time (one that computes): what keeps a path awake runs in the first case. */
static struct ibv_cq *gap_cq;

static void idle_gap(long spin_us, long sleep_us)
{
	if (sleep_us > 0) {
		struct timespec g = { sleep_us / 1000000, (sleep_us % 1000000) * 1000L };
		nanosleep(&g, NULL);
	}
	if (spin_us > 0) {
		uint64_t end = ticks() + (uint64_t)((double)spin_us * 1000.0 / ns_per_tick);
		struct ibv_wc none;
		while (ticks() < end)
			if (gap_cq)
				ibv_poll_cq(gap_cq, 0, &none);
	}
}

/* ---- ping-pong ------------------------------------------------------------------ */

static void run_lat(struct conn *c, int sock, int server, const struct params *pr, uint32_t size, uint8_t *sbuf,
		    uint8_t *rbuf[2], struct ibv_mr *smr, struct ibv_mr *rmr, double *samples)
{
	uint32_t iters = size > 65536 ? pr->iters_large : pr->iters;
	uint32_t total = pr->warm + iters, rlen = frame_len(size);
	uint64_t errors = 0, received = 0;
	struct ibv_wc wc[8];
	char go = 'g';
	long got = 0;

	if (server) {
		post_recv(c, rmr, rbuf[0], rlen, 0);
		post_recv(c, rmr, rbuf[1], rlen, 1);
		xwrite(sock, &go, 1);
		for (uint32_t i = 0; i < total; i++) {
			int have_recv = 0, have_send = i == 0;
			uint64_t which = 0;
			while (!have_recv || !have_send) {       /* the ping; and the previous pong has left */
				int n = ibv_poll_cq(c->cq, 8, wc);
				for (int k = 0; k < n; k++) {
					check_wc(&wc[k]);
					if (wc[k].opcode == IBV_WC_RECV) {
						have_recv = 1;
						which = wc[k].wr_id;
						if (wc[k].byte_len != size)
							errors++;
					} else {
						have_send = 1;
					}
				}
			}
			errors += check(rbuf[which], size, i + 1, (int)pr->verify);
			received++;
			fill(sbuf, pr->verify ? size : (size < 8 ? size : 8), i + 1);
			if (post_send(c, smr, sbuf, size, ID_SEND))
				fail("ibv_post_send");
			/* The pong first, then the receive for the ping after next: a credit
			 * is one more uncached store, kept out of the pong's way. */
			if (i + 2 < total)
				post_recv(c, rmr, rbuf[which], rlen, which);
			if (touch_len)
				touch_area();
		}
		for (int have = 0; !have;) {                    /* the last pong */
			int n = ibv_poll_cq(c->cq, 8, wc);
			for (int k = 0; k < n; k++) {
				check_wc(&wc[k]);
				have |= wc[k].opcode == IBV_WC_SEND;
			}
		}
		struct result res = { .count = received, .errors = errors };
		xwrite(sock, &res, sizeof(res));
		return;
	}
	xread(sock, &go, 1);
	post_recv(c, rmr, rbuf[0], rlen, 0);
	uint64_t run0 = ticks();
	for (uint32_t i = 0; i < total; i++) {
		int have_recv = 0, have_send = 0;
		uint64_t which = 0;
		fill(sbuf, pr->verify ? size : (size < 8 ? size : 8), i + 1);
		{
			const char *gp = getenv("RDMANY_PERF_GAP_POLL");
			gap_cq = gp && atoi(gp) ? c->cq : NULL;
		}
		if (wake_us >= 0 && (double)gap_spin_us > wake_us) {
			/* a silence, then one poll of the library (whatever keeps the path awake runs once: a
			 * "wake now"), then the rest of the silence, then the ping */
			struct ibv_wc none;
			idle_gap(gap_spin_us - (long)wake_us, gap_sleep_us);
			uint64_t w0 = ticks();
			ibv_poll_cq(c->cq, 0, &none);
			uint64_t w1 = ticks(), wend = w1 + (uint64_t)(wake_us * 1000.0 / ns_per_tick);
			if (wake_calls < sizeof(wake_call_ns) / sizeof(wake_call_ns[0]))
				wake_call_ns[wake_calls++] = (double)(w1 - w0) * ns_per_tick;
			/* RDMANY_PERF_WAKE_POLL=1: keep polling until the ping (an application that starts to poll
			 * WAKE us before it sends) instead of one poll and then nothing */
			const char *wp = getenv("RDMANY_PERF_WAKE_POLL");
			int keep = wp && atoi(wp);
			while (ticks() < wend)
				if (keep)
					ibv_poll_cq(c->cq, 0, &none);
		} else
		idle_gap(gap_spin_us, gap_sleep_us);
		uint64_t t0 = ticks();
		if (post_send(c, smr, sbuf, size, ID_SEND))
			fail("ibv_post_send");
		/* the receive of the NEXT pong (two buffers alternate, as in JACCL):
		 * its credit follows the ping instead of preceding it */
		if (i + 1 < total)
			post_recv(c, rmr, rbuf[(i + 1) & 1], rlen, (i + 1) & 1);
		while (!have_recv || !have_send) {
			int n = ibv_poll_cq(c->cq, 8, wc);
			for (int k = 0; k < n; k++) {
				check_wc(&wc[k]);
				if (wc[k].opcode == IBV_WC_RECV) {
					have_recv = 1;
					which = wc[k].wr_id;
					if (wc[k].byte_len != size)
						errors++;
				} else {
					have_send = 1;
				}
			}
		}
		uint64_t t1 = ticks();
		errors += check(rbuf[which], size, i + 1, (int)pr->verify);
		if (i >= pr->warm) {
			samples[got] = (double)(t1 - t0) * ns_per_tick / 2.0;
			if (rawf)
				fprintf(rawf, "lat %u %ld %.0f\n", size, got, samples[got]);
			got++;
		}
	}
	double total_ms = (double)(ticks() - run0) * ns_per_tick / 1e6;
	struct result res;
	xread(sock, &res, sizeof(res));
	double p[7];
	stats(samples, got, p);
	printf("R lat size=%u n=%ld warm=%u verify=%u gap_us=%ld sleep_us=%ld errors=%llu peer_errors=%llu total_ms=%.1f", size,
	       got, pr->warm, pr->verify, gap_spin_us, gap_sleep_us, (unsigned long long)errors,
	       (unsigned long long)res.errors, total_ms);
	print_stats("one_way_ns", p);
	if (wake_us >= 0 && wake_calls) {
		double w[7];
		stats(wake_call_ns, wake_calls, w);
		printf(" wake_us=%g wake_call_ns: p50=%.0f p90=%.0f p99=%.0f", wake_us, w[1], w[2], w[3]);
	}
	printf("\n");
	fflush(stdout);
	if (errors || res.errors)
		exit(3);
}

/* ---- streaming ---------------------------------------------------------------------- */

static void run_bw(struct conn *c, int sock, int server, const struct params *pr, uint32_t size, uint8_t *sbuf,
		   uint8_t *rarea, size_t rarea_len, struct ibv_mr *smr, struct ibv_mr *rmr, double *samples)
{
	uint32_t iters = size > 65536 ? pr->iters_large : pr->iters;
	uint32_t total = pr->warm + iters, rlen = frame_len(size);
	struct ibv_wc wc[32];
	char go = 'g';

	if (server) {
		uint32_t nbuf = 2 * pr->depth;
		if ((size_t)nbuf * rlen > rarea_len)
			nbuf = (uint32_t)(rarea_len / rlen);
		if (nbuf < 2)
			fail("receive area too small for this size");
		uint32_t posted = 0, done = 0;
		uint64_t errors = 0, bytes = 0, first = 0, last = 0, prev = 0;
		long got = 0;
		for (; posted < nbuf && posted < total; posted++)
			post_recv(c, rmr, rarea + (size_t)(posted % nbuf) * rlen, rlen, posted % nbuf);
		xwrite(sock, &go, 1);
		while (done < total) {
			int n = ibv_poll_cq(c->cq, 32, wc);
			if (!n)
				continue;
			uint64_t now = ticks();
			int counted = 0;
			for (int k = 0; k < n; k++) {
				check_wc(&wc[k]);
				uint8_t *buf = rarea + (size_t)wc[k].wr_id * rlen;
				errors += check(buf, size, done + 1, 0) + (wc[k].byte_len != size);
				done++;
				if (done == pr->warm + 1)
					first = now;            /* the clock starts at this message */
				else if (done > pr->warm + 1)
					counted++;
				if (posted < total) {
					post_recv(c, rmr, buf, rlen, wc[k].wr_id);
					posted++;
				}
			}
			if (counted && prev) {
				double per = (double)(now - prev) * ns_per_tick / counted;
				for (int j = 0; j < counted; j++)
					samples[got++] = per;
				bytes += (uint64_t)counted * size;
			}
			if (first)
				prev = now;
			last = now;
		}
		struct result res = { .count = done, .bytes = bytes, .errors = errors,
				      .ns = (uint64_t)((double)(last - first) * ns_per_tick) };
		stats(samples, got, res.p);
		xwrite(sock, &res, sizeof(res));
		return;
	}
	xread(sock, &go, 1);
	/* One buffer per send in flight: a request that waits for a credit keeps
	 * its buffer until its completion. */
	uint32_t sent = 0, completed = 0, nfree = pr->depth;
	uint32_t *freelist = malloc(sizeof(uint32_t) * pr->depth);
	for (uint32_t i = 0; i < pr->depth; i++)
		freelist[i] = i;
	uint64_t t0 = ticks();
	while (completed < total) {
		while (sent < total && nfree) {
			uint32_t slot = freelist[nfree - 1];
			uint8_t *buf = sbuf + (size_t)slot * rlen;
			fill(buf, size < 8 ? size : 8, sent + 1);
			int rc = post_send(c, smr, buf, size, slot);
			if (rc == ENOMEM)
				break;
			if (rc)
				fail("ibv_post_send");
			nfree--;
			sent++;
		}
		int n = ibv_poll_cq(c->cq, 32, wc);
		for (int k = 0; k < n; k++) {
			check_wc(&wc[k]);
			freelist[nfree++] = (uint32_t)wc[k].wr_id;
			completed++;
		}
	}
	free(freelist);
	double sender_ns = (double)(ticks() - t0) * ns_per_tick;
	struct result res;
	xread(sock, &res, sizeof(res));
	double mbps = res.ns ? (double)res.bytes / (double)res.ns * 1e3 : 0;
	printf("R bw size=%u n=%u warm=%u depth=%u errors=%llu MBps=%.1f msgs_per_s=%.0f sender_MBps=%.1f", size, iters,
	       pr->warm, pr->depth, (unsigned long long)res.errors, mbps,
	       res.ns ? (double)(res.count - pr->warm - 1) / (double)res.ns * 1e9 : 0,
	       (double)size * total / sender_ns * 1e3);
	print_stats("period_ns", res.p);
	printf("\n");
	fflush(stdout);
	if (res.errors)
		exit(3);
}


/* ---- experiments on the sending side ("x") ------------------------------------------- */

struct xctx {
	struct conn *c;
	struct ibv_mr *smr, *rmr;
	uint8_t *sbuf, *rbuf[2];
	uint32_t num;             /* pings sent */
	uint32_t budget;          /* pings the server expects */
	uint8_t *top;             /* upper half of the peer's bounce arena, through the window */
	size_t top_len;
	uint8_t *src;
	double base_rtt;          /* p50 of a plain ping round trip, ns */
	int scale;                /* percent */
};

/* One 8-byte ping and its pong; returns the tick at which both completions are in. */
static uint64_t x_ping(struct xctx *x)
{
	struct ibv_wc wc[8];
	int have_recv = 0, have_send = 0;

	if (x->num >= x->budget)
		fail("x: ping budget exhausted");
	uint32_t i = x->num++;
	fill(x->sbuf, 8, i + 1);
	if (post_send(x->c, x->smr, x->sbuf, 8, ID_SEND))
		fail("ibv_post_send");
	if (i + 1 < x->budget)
		post_recv(x->c, x->rmr, x->rbuf[(i + 1) & 1], FRAME, (i + 1) & 1);
	while (!have_recv || !have_send) {
		int n = ibv_poll_cq(x->c->cq, 8, wc);
		for (int k = 0; k < n; k++) {
			check_wc(&wc[k]);
			if (wc[k].opcode == IBV_WC_RECV)
				have_recv = 1;
			else
				have_send = 1;
		}
	}
	return ticks();
}

static inline void x_fence(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb st" ::: "memory");
#elif defined(__x86_64__)
	_mm_sfence();
#endif
}

enum { XM_MEMCPY, XM_NT, XM_STPQ, XM_W64, XM_COUNT };
static const char *const xm_names[XM_COUNT] = { "memcpy", "nt64", "stpq", "w64" };

/* dst 64-byte aligned, n a multiple of 64: every store is naturally aligned */
static void x_copy(int method, uint8_t *dst, const uint8_t *src, size_t n)
{
	switch (method) {
	case XM_MEMCPY:
		memcpy(dst, src, n);
		break;
#if defined(__aarch64__)
	case XM_NT:
		for (; n >= 64; dst += 64, src += 64, n -= 64)
			__asm__ volatile("ldp q0, q1, [%1]\n\tldp q2, q3, [%1, #32]\n\tstnp q0, q1, [%0]\n\tstnp q2, q3, [%0, #32]"
					 :: "r"(dst), "r"(src) : "v0", "v1", "v2", "v3", "memory");
		break;
	case XM_STPQ:
		for (; n >= 64; dst += 64, src += 64, n -= 64)
			__asm__ volatile("ldp q0, q1, [%1]\n\tldp q2, q3, [%1, #32]\n\tstp q0, q1, [%0]\n\tstp q2, q3, [%0, #32]"
					 :: "r"(dst), "r"(src) : "v0", "v1", "v2", "v3", "memory");
		break;
#endif
	default:
		for (size_t i = 0; i < n; i += 8) {
			uint64_t v;
			memcpy(&v, src + i, 8);
			*(volatile uint64_t *)(dst + i) = v;
		}
		break;
	}
}

static void x_line(const char *name, const char *cond, double *v, long n)
{
	double p[7];
	stats(v, n, p);
	printf(" | %s%s ns: p50=%.0f p90=%.0f p99=%.0f p999=%.0f max=%.0f mean=%.0f", name, cond, p[1], p[2], p[3], p[4], p[5],
	       p[6]);
}

static long x_iters(const struct xctx *x, long n)
{
	long v = n * x->scale / 100;
	return v < 5 ? 5 : v;
}

static void x_base(struct xctx *x, double *a)
{
	long n = x_iters(x, 3000);
	for (long i = 0; i < 200; i++)
		x_ping(x);
	for (long i = 0; i < n; i++) {
		uint64_t t0 = ticks();
		a[i] = (double)(x_ping(x) - t0) * ns_per_tick;
	}
	double p[7];
	stats(a, n, p);
	x->base_rtt = p[1];
	printf("X base n=%ld | ping round trip ns: p50=%.0f p90=%.0f p99=%.0f p999=%.0f max=%.0f mean=%.0f\n", n, p[1], p[2], p[3],
	       p[4], p[5], p[6]);
}

/* Does the path doze? Pings after a busy gap (processor awake) and after a sleep. */
static void x_gap(struct xctx *x, double *a)
{
	static const struct { long spin, slp, n; } plan[] = {
		{ 10, 0, 2000 }, { 30, 0, 2000 }, { 100, 0, 2000 }, { 1000, 0, 1000 }, { 10000, 0, 200 }, { 100000, 0, 30 },
		{ 0, 1000, 500 }, { 0, 10000, 200 }, { 0, 100000, 30 },
	};
	for (unsigned k = 0; k < sizeof(plan) / sizeof(plan[0]); k++) {
		long n = x_iters(x, plan[k].n);
		for (long i = 0; i < n; i++) {
			idle_gap(plan[k].spin, plan[k].slp);
			uint64_t t0 = ticks();
			a[i] = (double)(x_ping(x) - t0) * ns_per_tick / 2.0;
		}
		printf("X gap spin_us=%ld sleep_us=%ld n=%ld", plan[k].spin, plan[k].slp, n);
		x_line("one_way", "", a, n);
		printf("\n");
	}
}

/* A partly filled 64-byte line, then the store fence: what does the fence cost, and
 * does filling the line (pad) or touching its last word (last) change it? */
static void x_fence_exp(struct xctx *x, double *a, double *b, double *d)
{
	static const int fills[] = { 8, 16, 32, 48, 56, 64 };
	static const char *const variants[] = { "plain", "pad", "last" };
	long n = x_iters(x, 1000);
	size_t lines = x->top_len / 256;

	for (unsigned f = 0; f < sizeof(fills) / sizeof(fills[0]); f++) {
		for (int v = 0; v < 3; v++) {
			if (fills[f] == 64 && v)
				continue;
			for (long i = 0; i < n; i++) {
				uint8_t *dst = x->top + ((size_t)i % lines) * 256;
				uint64_t t0 = ticks();
				for (int o = 0; o < fills[f]; o += 8)
					*(volatile uint64_t *)(dst + o) = (uint64_t)i;
				if (v == 1)
					for (int o = fills[f]; o < 64; o += 8)
						*(volatile uint64_t *)(dst + o) = 0;
				else if (v == 2 && fills[f] < 64)
					*(volatile uint64_t *)(dst + 56) = 0;
				uint64_t t1 = ticks();
				x_fence();
				uint64_t t2 = ticks();
				uint64_t t3 = x_ping(x);
				a[i] = (double)(t1 - t0) * ns_per_tick;
				b[i] = (double)(t2 - t1) * ns_per_tick;
				d[i] = (double)(t3 - t2) * ns_per_tick / 2.0;
			}
			printf("X fence fill=%d variant=%s n=%ld", fills[f], variants[v], n);
			x_line("stores", "", a, n);
			x_line("fence", "", b, n);
			x_line("ping_one_way_after", "", d, n);
			printf("\n");
		}
	}
}

struct xworker {
	pthread_t tid;
	struct xctx *x;
	int index, method;
	uint8_t *dst;
	const uint8_t *src;
	size_t len;
	atomic_uint go, done;
	atomic_int stop;
};

static void *x_worker(void *arg)
{
	struct xworker *w = arg;
	unsigned seen = 0;
#if defined(__APPLE__)
	const char *qos = getenv("RDMANY_PERF_QOS");
	if (!(qos && !strcmp(qos, "leave")))
		pthread_set_qos_class_self_np(qos && !strcmp(qos, "background") ? QOS_CLASS_BACKGROUND : QOS_CLASS_USER_INTERACTIVE,
					      0);
#endif
	for (;;) {
		unsigned g = atomic_load_explicit(&w->go, memory_order_acquire);
		if (atomic_load_explicit(&w->stop, memory_order_relaxed))
			return NULL;
		if (g == seen)
			continue;
		seen = g;
		x_copy(w->method, w->dst, w->src, w->len);
		x_fence();
		atomic_store_explicit(&w->done, g, memory_order_release);
	}
}

/* Copy into the window with `threads` threads, fence, then a ping whose round trip
 * shows when the stores have drained (posted writes of one requester keep their order). */
static void x_copy_exp(struct xctx *x, int threads, double *a, double *b, double *d)
{
	static const size_t sizes[] = { 4096, 16384, 65536, 524288, 2097152 };
	static const long iters[] = { 1000, 1000, 400, 80, 24 };
	struct xworker w[4];
	memset(w, 0, sizeof(w));
	for (int t = 1; t < threads; t++) {
		w[t].x = x;
		w[t].index = t;
		pthread_create(&w[t].tid, NULL, x_worker, &w[t]);
	}
	for (int m = 0; m < XM_COUNT; m++) {
#if !defined(__aarch64__)
		if (m == XM_NT || m == XM_STPQ)
			continue;
#endif
		if (threads > 1 && m != XM_MEMCPY && m != XM_NT)
			continue;
		for (unsigned k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
			size_t size = sizes[k];
			if (size > x->top_len || (threads > 1 && size < 65536))
				continue;
			long n = x_iters(x, (m == XM_STPQ || m == XM_W64) && size > 65536 ? iters[k] / 4 : iters[k]);
			size_t part = (size / (size_t)threads) & ~(size_t)63;
			unsigned gen = 0;
			for (long i = 0; i < n; i++) {
				gen++;
				uint64_t t0 = ticks();
				for (int t = 1; t < threads; t++) {
					w[t].method = m;
					w[t].dst = x->top + (size_t)t * part;
					w[t].src = x->src + (size_t)t * part;
					w[t].len = t == threads - 1 ? size - (size_t)t * part : part;
					atomic_store_explicit(&w[t].go, gen, memory_order_release);
				}
				x_copy(m, x->top, x->src, threads > 1 ? part : size);
				uint64_t t1 = ticks();
				x_fence();
				for (int t = 1; t < threads; t++)
					while (atomic_load_explicit(&w[t].done, memory_order_acquire) != gen)
						;
				uint64_t t2 = ticks();
				uint64_t t3 = x_ping(x);
				a[i] = (double)(t2 - t0) * ns_per_tick;                 /* the sender is done */
				b[i] = (double)(t2 - t1) * ns_per_tick;                 /* fence (and the other threads) */
				d[i] = (double)(t3 - t0) * ns_per_tick - x->base_rtt / 2.0;     /* visible at the peer, about */
			}
			double p[7], q[7];
			stats(a, n, p);
			stats(d, n, q);
			printf("X copy method=%s threads=%d size=%zu n=%ld sender_MBps=%.0f end_to_end_MBps=%.0f", xm_names[m], threads,
			       size, n, (double)size / p[1] * 1e3, (double)size / q[1] * 1e3);
			printf(" | sender ns: p50=%.0f p99=%.0f max=%.0f", p[1], p[3], p[5]);
			x_line("fence_and_join", "", b, n);
			printf(" | visible ns: p50=%.0f p90=%.0f p99=%.0f p999=%.0f max=%.0f\n", q[1], q[2], q[3], q[4], q[5]);
			fflush(stdout);
		}
	}
	for (int t = 1; t < threads; t++) {
		atomic_store(&w[t].stop, 1);
		pthread_join(w[t].tid, NULL);
	}
}

static int x_has(const char *list, const char *name)
{
	size_t l = strlen(name);
	for (const char *p = list; p && *p;) {
		if (!strncmp(p, name, l) && (p[l] == ',' || !p[l]))
			return 1;
		p = strchr(p, ',');
		if (p)
			p++;
	}
	return !list || !*list;
}

static void run_x(struct conn *c, int sock, const struct params *pr, uint8_t *sbuf, uint8_t *rbuf[2], struct ibv_mr *smr,
		  struct ibv_mr *rmr, const char *list, int scale)
{
	struct xctx x = { .c = c, .smr = smr, .rmr = rmr, .sbuf = sbuf, .rbuf = { rbuf[0], rbuf[1] }, .budget = pr->iters,
			  .scale = scale };
	void *wc = NULL;
	size_t wc_len = 0, area = 0;
	char go = 'g';
	long cap = 4096;
	double *a = malloc(sizeof(double) * cap), *b = malloc(sizeof(double) * cap), *d = malloc(sizeof(double) * cap);

	xread(sock, &go, 1);
	post_recv(c, rmr, rbuf[0], FRAME, 0);
	x_base(&x, a);          /* also brings the channel up */
	if (!rdmany_debug_qp_window || rdmany_debug_qp_window(c->qp, &wc, &wc_len, &area))
		fail("x: no access to the window (not this project's library?)");
	/* the window mapping starts at the peer's payload base, where its bounce arena begins; its upper half */
	x.top = (uint8_t *)wc + area / 2;
	x.top_len = area / 2;
	if (posix_memalign((void **)&x.src, 16384, x.top_len))
		fail("out of memory");
	for (size_t i = 0; i < x.top_len; i += 8)
		memcpy(x.src + i, &i, 8);
	printf("I x: window payload mapping %p, peer area %zu bytes, raw stores into its upper half (%zu bytes)\n", wc, area,
	       x.top_len);
	if (x_has(list, "gap"))
		x_gap(&x, a);
	if (x_has(list, "fence"))
		x_fence_exp(&x, a, b, d);
	if (x_has(list, "copy"))
		x_copy_exp(&x, 1, a, b, d);
	if (x_has(list, "threads"))
		for (int t = 2; t <= 4; t++)
			x_copy_exp(&x, t, a, b, d);
	x_base(&x, a);
	printf("I x: %u pings used of %u\n", x.num, x.budget);
	/* the server waits for its whole budget: the rest goes out as plain pings */
	while (x.num < x.budget)
		x_ping(&x);
	struct result res;
	xread(sock, &res, sizeof(res));
	printf("X end peer_errors=%llu\n", (unsigned long long)res.errors);
	fflush(stdout);
}

/* ---- main ------------------------------------------------------------------------------ */

/* Is a (network order) an address of one of this host's interfaces? */
static int addr_is_local(struct in_addr a)
{
	struct ifaddrs *ifa, *i;
	int yes = 0;

	if (getifaddrs(&ifa))
		return 0;
	for (i = ifa; i && !yes; i = i->ifa_next)
		if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET &&
		    ((struct sockaddr_in *)(void *)i->ifa_addr)->sin_addr.s_addr == a.s_addr)
			yes = 1;
	freeifaddrs(ifa);
	return yes;
}

/* The device's designated address, as the connection manager finds it (rdmany/cm/rcm.c, dev_designated): an IPv4-mapped
 * GID at index 1 to 3 that is an address of this host. 1 found. */
static int designated_addr(struct ibv_context *ctx, struct in_addr *out)
{
	static const uint8_t v4[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
	union ibv_gid g;

	for (int i = 1; i <= 3; i++) {
		if (ibv_query_gid(ctx, 1, i, &g) || memcmp(g.raw, v4, 12) || !memcmp(g.raw + 12, "\0\0\0\0", 4))
			continue;
		memcpy(&out->s_addr, g.raw + 12, 4);
		if (addr_is_local(*out))
			return 1;
	}
	return 0;
}

/* The listening side: bound where it was told (bind_any: every interface; else bind_addr), one connection at a time;
 * the first client whose parameters are in range is the test's (*pr), others are closed with a line. A client that
 * sends nothing within 10 s is closed too. */
static int tcp_listen_accept(const struct in_addr *bind_addr, int bind_any, int port, struct params *pr)
{
	struct sockaddr_in sa;
	struct timeval tv = { 10, 0 }, none = { 0, 0 };
	int one = 1, fd = socket(AF_INET, SOCK_STREAM, 0);
	char ip[INET_ADDRSTRLEN];

	if (fd < 0)
		die("socket");
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	sa.sin_addr.s_addr = bind_any ? htonl(INADDR_ANY) : bind_addr->s_addr;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) || listen(fd, 4))
		die("bind/listen");
	inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof(ip));
	printf("I listen=%s:%d (%s)\n", ip, port, bind_any ? "every interface: -A" :
	       "the address given; -A for every interface");
	for (;;) {
		struct sockaddr_in from;
		socklen_t flen = sizeof(from);
		size_t got = 0;
		const char *why = NULL;
		int conn = accept(fd, (struct sockaddr *)&from, &flen);

		if (conn < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			die("accept");
		}
		setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		while (got < sizeof(*pr)) {
			ssize_t r = read(conn, (char *)pr + got, sizeof(*pr) - got);

			if (r <= 0)
				break;
			got += (size_t)r;
		}
		if (got < sizeof(*pr))
			why = "its parameters did not come whole within 10 s";
		else
			why = params_bad(pr);
		if (!why) {
			setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, &none, sizeof(none));
			close(fd);
			setsockopt(conn, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
			return conn;
		}
		inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
		fprintf(stderr, "rdmany_perf: a client from %s:%u refused: %s; its connection closed, the next one awaited\n", ip,
			(unsigned)ntohs(from.sin_port), why);
		close(conn);
		memset(pr, 0, sizeof(*pr));
	}
}

/* The connecting side: to the listener at server_addr, port */
static int tcp_connect(const char *server_addr, int port)
{
	struct sockaddr_in sa;
	int one = 1, tries = 0, fd = socket(AF_INET, SOCK_STREAM, 0);

	if (fd < 0)
		die("socket");
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, server_addr, &sa.sin_addr) != 1)
		fail("server address must be an IPv4 address");
	/* The listener may not be there yet. A socket whose connect failed
	 * cannot be used again on every system: a new one per attempt. */
	while (connect(fd, (struct sockaddr *)&sa, sizeof(sa))) {
		if (++tries > 400)
			die("connect");
		close(fd);
		usleep(100000);
		fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0)
			die("socket");
	}
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	return fd;
}

int main(int argc, char **argv)
{
	const char *devname = NULL, *server_addr = NULL, *sizes = NULL, *rawpath = NULL, *xlist = NULL, *bind_arg = NULL;
	int port = 18515, cpu = -1, opt, xmode = 0, n_given = 0, bind_any = 0;
	struct params pr;

	memset(&pr, 0, sizeof(pr));
	pr.iters = 10000;
	pr.iters_large = 0;
	pr.warm = 200;
	pr.depth = 16;
	if (argc < 2 || (strcmp(argv[1], "lat") && strcmp(argv[1], "bw") && strcmp(argv[1], "x"))) {
		fprintf(stderr, "usage: rdmany_perf lat|bw|x [-d dev] [-p port] [-a addr | -A] [-s sizes] [-n iters] [-w warm] "
				"[-D depth] [-c cpu] [-v] [-r file] [-g usec] [-G usec] [-x list] [server-address]\n"
				"Without a server address it listens on its device's designated address (as the connection "
				"manager finds it), else on 127.0.0.1, or on -a's address, or with -A on every interface: whoever "
				"can reach that address and port can connect and start a test, which runs once and ends.\n");
		return 2;
	}
	pr.mode = !strcmp(argv[1], "bw");
	xmode = !strcmp(argv[1], "x");
	optind = 2;
	while ((opt = getopt(argc, argv, "d:p:a:As:n:N:w:D:c:vRr:g:G:x:")) != -1) {
		switch (opt) {
		case 'd': devname = optarg; break;
		case 'p': port = atoi(optarg); break;
		case 'a': bind_arg = optarg; break;
		case 'A': bind_any = 1; break;
		case 's': sizes = optarg; break;
		case 'g': gap_spin_us = atol(optarg); break;
		case 'G': gap_sleep_us = atol(optarg); break;
		case 'x': xlist = optarg; break;
		case 'n': pr.iters = (uint32_t)strtoul(optarg, NULL, 0); n_given = 1; break;
		case 'N': pr.iters_large = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'w': pr.warm = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'D': pr.depth = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'c': cpu = atoi(optarg); break;
		case 'v': pr.verify = 1; break;
		case 'R': pr.reverse = 1; break;
		case 'r': rawpath = optarg; break;
		default: return 2;
		}
	}
	if (optind < argc)
		server_addr = argv[optind];
	int xscale = 100;
	if (xmode) {
		/* the other side is a plain "lat" echo of 8-byte pings with a budget of
		 * pings: "rdmany_perf lat" when this side connects, or, when this side
		 * listens, "rdmany_perf lat -R -w 0 -n 120000 -s 8 <address>" */
		if (n_given)
			xscale = (int)pr.iters;
		if (pr.reverse)
			fail("x: -R belongs to the echoing side");
		pr.iters = 120000;
		pr.warm = 0;
		sizes = "8";
	}
	if (!pr.iters_large)
		pr.iters_large = pr.iters >= 10 ? pr.iters / 10 : pr.iters;
	if (!pr.depth)
		pr.depth = 1;
	if (!sizes)
		sizes = pr.mode ? "4096,16384,65536,524288,1048576" : "8,64,256,1024,4096,8192,16384,65536,262144,1048576";
	while (*sizes && pr.nsizes < MAX_SIZES) {
		char *end;
		size_gap[pr.nsizes] = -1;
		pr.sizes[pr.nsizes] = (uint32_t)strtoul(sizes, &end, 0);
		size_wake[pr.nsizes] = -1;
		if (*end == '@')                /* SIZE@USEC: this size with its own busy gap (lat, client) */
			size_gap[pr.nsizes] = strtol(end + 1, &end, 0);
		if (*end == '@')                /* SIZE@USEC@WAKE: and one poll of the library WAKE us before the ping */
			size_wake[pr.nsizes] = strtod(end + 1, &end);
		pr.nsizes++;
		sizes = *end == ',' ? end + 1 : end;
	}
	const char *bad = params_bad(&pr);
	if (bad) {
		fprintf(stderr, "rdmany_perf: %s\n", bad);
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	signals_to_a_thread();
	if (cpu >= 0) {
#ifdef __linux__
		cpu_set_t set;
		CPU_ZERO(&set);
		CPU_SET(cpu, &set);
		if (sched_setaffinity(0, sizeof(set), &set))
			perror("sched_setaffinity");
#endif
	}
	calibrate();
	if (rawpath)
		rawf = fopen(rawpath, "w");

	int listener = server_addr == NULL;
	struct conn c;
	memset(&c, 0, sizeof(c));
	/* The listener opens its device before it accepts: it is attached, its
	 * receive area mapped and registered, when the other side starts. */
	if (listener)
		dev_open(&c, devname);
	int sock;
	if (listener) {
		/* where to listen: -A every interface, -a an address, else the device's designated address, else 127.0.0.1 */
		struct in_addr ba;
		if (bind_arg) {
			if (inet_pton(AF_INET, bind_arg, &ba) != 1)
				fail("-a: an IPv4 address");
		} else if (!bind_any && !designated_addr(c.ctx, &ba)) {
			inet_pton(AF_INET, "127.0.0.1", &ba);
		}
		sock = tcp_listen_accept(&ba, bind_any, port, &pr);
		if (xmode && (!pr.reverse || pr.mode || pr.nsizes != 1 || pr.sizes[0] != 8 || pr.warm))
			fail("x on the listening side: the other side must run rdmany_perf lat -R -w 0 -n <budget> -s 8");
	} else {
		sock = tcp_connect(server_addr, port);
		xwrite(sock, &pr, sizeof(pr));
	}
	/* test role: the "server" echoes (lat) or receives (bw) */
	int server = pr.reverse ? !listener : listener;
	printf("I role=%s mode=%s cpu=%d ns_per_tick=%.6f iters=%u iters_large=%u warm=%u depth=%u verify=%u\n",
	       server ? "server" : "client", pr.mode ? "bw" : "lat", cpu, ns_per_tick, pr.iters, pr.iters_large, pr.warm,
	       pr.depth, pr.verify);
	if (!listener)
		dev_open(&c, devname);
	conn_open(&c, (int)pr.depth);
	xwrite(sock, &c.local, sizeof(c.local));
	xread(sock, &c.remote, sizeof(c.remote));

	uint32_t max_size = FRAME;
	for (uint32_t i = 0; i < pr.nsizes; i++)
		if (frame_len(pr.sizes[i]) > max_size)
			max_size = frame_len(pr.sizes[i]);
	size_t page = (size_t)sysconf(_SC_PAGESIZE);
	size_t rarea_len = pr.mode ? (size_t)16 << 20 : 2 * (size_t)max_size;
	if (pr.mode && rarea_len < 2 * (size_t)max_size)
		rarea_len = 2 * (size_t)max_size;
	size_t sarea_len = pr.mode ? (size_t)pr.depth * max_size : max_size;
	uint8_t *sbuf = NULL, *rarea = NULL;
	/* RDMANY_PERF_SKEW=N (lat): the buffers start N bytes into their regions, so that a transport that moves
	 * caller memory itself is given addresses off every boundary; the regions stay whole pages. */
	size_t skew = !pr.mode && getenv("RDMANY_PERF_SKEW") ? (size_t)strtoul(getenv("RDMANY_PERF_SKEW"), NULL, 0) : 0;
	if (skew) {
		rarea_len = (rarea_len + skew + page - 1) / page * page;
		sarea_len = (sarea_len + skew + page - 1) / page * page;
	}
	if (posix_memalign((void **)&sbuf, page, sarea_len) || posix_memalign((void **)&rarea, page, rarea_len))
		fail("out of memory");
	memset(sbuf, 0, sarea_len);
	memset(rarea, 0, rarea_len);
	int access = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE;
	struct ibv_mr *smr = ibv_reg_mr(c.pd, sbuf, sarea_len, access);
	struct ibv_mr *rmr = ibv_reg_mr(c.pd, rarea, rarea_len, access);
	if (!smr || !rmr)
		die("ibv_reg_mr");
	conn_connect(&c);
	void *metal = NULL, *marea = NULL;
	size_t marea_len = 0;
	uint64_t mbus = 0;
	if (getenv("RDMANY_PERF_METAL") && rdmany_metal_wrap && rdmany_debug_qp_area &&
	    !rdmany_debug_qp_area(c.qp, &marea, &marea_len, &mbus)) {
		printf("I metal: receive area %p, %zu bytes, bus 0x%llx\n", marea, marea_len, (unsigned long long)mbus);
		metal = rdmany_metal_wrap(marea, marea_len);
	}
	if (getenv("RDMANY_PERF_TOUCH") && rdmany_debug_qp_area) {
		void *ta = NULL;
		size_t tl = 0;
		uint64_t tb = 0;
		if (!rdmany_debug_qp_area(c.qp, &ta, &tl, &tb)) {
			touch_p = (const uint8_t *)ta + tl / 2;
			touch_len = (size_t)strtoul(getenv("RDMANY_PERF_TOUCH"), NULL, 0);
			if (touch_len > tl / 2)
				touch_len = tl / 2;
			printf("I touch: %zu bytes of the upper half of the receive area read after each pong\n", touch_len);
		}
	}
	uint32_t most = pr.warm + (pr.iters > pr.iters_large ? pr.iters : pr.iters_large) + 16;
	double *samples = malloc(sizeof(double) * most);
	uint8_t *rbuf[2] = { rarea + skew, rarea + skew + max_size };

	for (uint32_t i = 0; i < pr.nsizes; i++) {
		if (xmode)
			run_x(&c, sock, &pr, sbuf, rbuf, smr, rmr, xlist, xscale);
		else if (pr.mode)
			run_bw(&c, sock, server, &pr, pr.sizes[i], sbuf, rarea, rarea_len, smr, rmr, samples);
		else {
			long all = gap_spin_us;
			if (size_gap[i] >= 0)
				gap_spin_us = size_gap[i];
			wake_us = size_wake[i];
			wake_calls = 0;
			run_lat(&c, sock, server, &pr, pr.sizes[i], sbuf + skew, rbuf, smr, rmr, samples);
			gap_spin_us = all;
		}
	}
	if (metal && rdmany_metal_check)
		rdmany_metal_check(metal, marea, marea_len);
	char bye = 'b';
	if (server)
		xread(sock, &bye, 1);
	else
		xwrite(sock, &bye, 1);
	fflush(stdout);
	if (rawf)
		fclose(rawf);
	ibv_destroy_qp(c.qp);
	ibv_destroy_cq(c.cq);
	ibv_dereg_mr(smr);
	ibv_dereg_mr(rmr);
	ibv_dealloc_pd(c.pd);
	ibv_close_device(c.ctx);
	close(sock);
	printf("I done\n");
	return 0;
}
