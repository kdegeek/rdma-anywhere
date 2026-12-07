/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rcm.c - the connection manager in user space: the kernel's `ucma` commands answered in the process.
 *
 * rcm.h says what it is for and its settings; rcm_wire.h what two managers say to each other. Section 25 of
 * the engine's design notes is the reader's description. In short:
 *
 *   - An event channel is one end of a socket pair: the manager writes a byte there for each event it queues, and
 *     GET_EVENT takes the event and the byte, so the descriptor is readable exactly while an event waits.
 *   - An identifier is bound to a device when its address names one (a designated address of exactly one device),
 *     when the route to its destination leaves from such an address, or when the destination's manager says over
 *     TCP which cable joins the two hosts (a probe: HELLO and HELLO_REPLY). Failing all three, the one active
 *     device of this host if there is only one.
 *   - A listener is a TCP socket per address it may be reached at (RDMANY_CM_LISTEN), on the connection-manager
 *     port plus RCM_PORT_OFFSET. A connection request is one TCP connection: HELLO, HELLO_REPLY, then REQ; the
 *     connection stays open as long as the connection does, and carries DREQ and DREP.
 *   - Queue pair attributes (INIT_QP_ATTR) are what the kernel's InfiniBand manager would give, for a path that is
 *     the cable between the two ends. librdmacm itself moves the queue pairs.
 *
 * One lock (g_lock) covers everything; a thread of the manager's own polls the sockets and runs the timers, under
 * the lock except while it sleeps in poll(). Commands run under the lock in the caller's thread; a GET_EVENT that
 * waits does so on its channel's condition. The provider's functions are called under the lock (a device's queries,
 * its first context); the provider never calls back into the manager. Each queue pair librdmacm makes is reported
 * to the provider (rdmany_ucma_qp_made: its owner reads its statuses), outside the lock.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifndef __APPLE__
#include <link.h>
#include <sys/random.h>
#endif

#include "rcm.h"
#include "rcm_abi.h"
#include "rcm_sys.h"
#include "rcm_wire.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0		/* macOS: SO_NOSIGPIPE is set on each socket instead */
#endif

#define RCM_MAX_DEVS		32
#define RCM_MAX_LSOCK		8	/* TCP sockets of one listener */
#define RCM_MAX_HANDSHAKES	64	/* passive TCP connections not yet a connection request, per process */
#define RCM_HANDSHAKES_PER_SOURCE 4	/* of those, from one source address */
#define RCM_HANDSHAKE_MS	2000	/* for each step of a passive handshake (a client sends at once) */
#define RCM_DEFER_MAX		64	/* accepted beyond those caps, unanswered until a slot frees, per listener, */
#define RCM_DEFER_PER_SOURCE	32	/* of which from one source address */
#define RCM_DEFER_MS		10000	/* then closed */
#define RCM_KEEPIDLE_S		10	/* TCP keep-alive on every session: idle before the first probe, */
#define RCM_KEEPINTVL_S		2	/* between probes, */
#define RCM_KEEPCNT		3	/* and probes unanswered before the session is taken for lost */
#define RCM_DREQ_MS		1000	/* a DREQ not answered is taken as answered after this long */
#define RCM_TIMEWAIT_MS		200	/* from a connection's end to its TIMEWAIT_EXIT (InfiniBand's time-wait) */
/* The destroy's grace (destroy_grace): how long after an event is signalled a destroy of its identifier waits for a
 * thread on its way to take it. On an M1, traced (2026-12-01), rping's event thread came back from poll() 48 to 92 us
 * after the DREP reached the manager, and entered rdma_get_cm_event 70 to 135 us after it; the bound is about fifteen
 * times that. macOS only by default (RDMANY_CM_DESTROY_GRACE): on Linux
 * rping's client never met the window, with this manager as with the kernel's. */
#define RCM_DESTROY_GRACE_US	2000
#ifdef __APPLE__
#define RCM_DESTROY_GRACE_DEFAULT 1
#else
#define RCM_DESTROY_GRACE_DEFAULT 0
#endif
#define RCM_MAX_IDS		65536
#define RCM_BACKLOG_MAX		1024
#define RCM_UDP_QKEY		0x01234567u
#define RCM_PROBE_MS		2000	/* a probe with no time limit of its own */
#define RCM_FEATURES		0u	/* HELLO's feature word: none yet */
#define RCM_AF_IB		27	/* librdmacm's AF_IB (infiniband/ib.h): native InfiniBand addresses, not served */

/* ---- settings ---------------------------------------------------------------------------------------------- */

enum { LISTEN_DESIGNATED, LISTEN_ANY, LISTEN_LIST };

#define RCM_MAX_LISTEN_ADDRS 8

static struct {
	int off;
	int debug;
	int listen_mode;
	struct sockaddr_storage listen_addr[RCM_MAX_LISTEN_ADDRS];
	int nlisten_addr;
	unsigned int timeout_ms;
	char devices[512];	/* RDMANY_CM_DEVICES, ",name,name," (empty: every device of the project) */
	unsigned int routed;	/* RDMANY_NODE, as the provider reads it (1 to 254; 0: not routed) */
	struct sockaddr_storage peers[RCM_MAX_LISTEN_ADDRS];	/* RDMANY_CM_PEERS: the sources a listener takes */
	int npeers;		/* 0: any source */
	unsigned int destroy_grace_us;	/* RDMANY_CM_DESTROY_GRACE: the destroy's grace (0: off) */
	int peers_set;		/* RDMANY_CM_PEERS was set (even to nothing valid: then no source) */
} g_cfg;

static pthread_once_t g_cfg_once = PTHREAD_ONCE_INIT;

/* A line on stderr, "rdmany cm: " and the message, formatted whole and written with one write(2): a process's lines
 * do not cut into another's on an output they share (fprintf on an unbuffered stream writes a long line in pieces). */
static void rcm_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void rcm_log(const char *fmt, ...)
{
	static const char pre[] = "rdmany cm: ";
	char line[2048];
	const char *p = line;
	size_t n = sizeof(pre) - 1;
	va_list ap;
	int k, e = errno;

	memcpy(line, pre, n);
	va_start(ap, fmt);
	k = vsnprintf(line + n, sizeof(line) - n - 1, fmt, ap);
	va_end(ap);
	n += k < 0 ? 0 : (size_t)k < sizeof(line) - n - 1 ? (size_t)k : sizeof(line) - n - 2;
	line[n++] = '\n';
	while (n > 0) {
		ssize_t w = write(fileno(stderr), p, n);

		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			break;
		p += w;
		n -= (size_t)w;
	}
	errno = e;
}

#define DBG(...) do { if (g_cfg.debug) rcm_log(__VA_ARGS__); } while (0)

static int parse_addr(const char *s, struct sockaddr_storage *ss)
{
	struct sockaddr_in *a4 = (struct sockaddr_in *)ss;
	struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)ss;

	memset(ss, 0, sizeof(*ss));
	if (inet_pton(AF_INET, s, &a4->sin_addr) == 1) {
		a4->sin_family = AF_INET;
		return 0;
	}
	if (inet_pton(AF_INET6, s, &a6->sin6_addr) == 1) {
		a6->sin6_family = AF_INET6;
		return 0;
	}
	return -1;
}

static void cfg_init(void)
{
	const char *v;

	g_cfg.off = (v = getenv("RDMANY_CM")) && *v && !strtoul(v, NULL, 0);
	if ((v = getenv("RDMANY_CM_DEVICES")) && *v)
		snprintf(g_cfg.devices, sizeof(g_cfg.devices), ",%s,", v);
	if ((v = getenv("RDMANY_NODE")) && *v) {
		unsigned long n = strtoul(v, NULL, 0);

		g_cfg.routed = n > 254 ? 0 : (unsigned int)n;	/* provider.c, route_config */
	}
	g_cfg.debug = (v = getenv("RDMANY_CM_DEBUG")) && *v && strtoul(v, NULL, 0);
	v = getenv("RDMANY_CM_DESTROY_GRACE");
	g_cfg.destroy_grace_us = (v && *v ? strtoul(v, NULL, 0) != 0 : RCM_DESTROY_GRACE_DEFAULT) ? RCM_DESTROY_GRACE_US : 0;
#ifdef RDMANY_TESTING
	/* testing builds: another bound, so that the suites test the grace with room for a loaded host */
	if (g_cfg.destroy_grace_us && (v = getenv("RCM_TEST_DESTROY_GRACE_US")) && *v)
		g_cfg.destroy_grace_us = (unsigned int)strtoul(v, NULL, 0);
#endif
	g_cfg.timeout_ms = 30000;
	if ((v = getenv("RDMANY_CM_TIMEOUT_MS")) && *v)
		g_cfg.timeout_ms = (unsigned int)strtoul(v, NULL, 0);
	if (!g_cfg.timeout_ms)
		g_cfg.timeout_ms = 30000;
	if ((v = getenv("RDMANY_CM_PEERS")) && *v) {
		char copy[512], *save = NULL, *tok;

		g_cfg.peers_set = 1;
		snprintf(copy, sizeof(copy), "%s", v);
		for (tok = strtok_r(copy, ",", &save); tok && g_cfg.npeers < RCM_MAX_LISTEN_ADDRS;
		     tok = strtok_r(NULL, ",", &save)) {
			if (parse_addr(tok, &g_cfg.peers[g_cfg.npeers]))
				rcm_log("RDMANY_CM_PEERS: '%s' is not an IP address: left out", tok);
			else
				g_cfg.npeers++;
		}
	}
	g_cfg.listen_mode = LISTEN_DESIGNATED;
	v = getenv("RDMANY_CM_LISTEN");
	if (!v || !*v || !strcmp(v, "designated"))
		return;
	if (!strcmp(v, "any")) {
		g_cfg.listen_mode = LISTEN_ANY;
		return;
	}
	g_cfg.listen_mode = LISTEN_LIST;
	char copy[512], *save = NULL, *tok;

	snprintf(copy, sizeof(copy), "%s", v);
	for (tok = strtok_r(copy, ",", &save); tok && g_cfg.nlisten_addr < RCM_MAX_LISTEN_ADDRS;
	     tok = strtok_r(NULL, ",", &save)) {
		if (parse_addr(tok, &g_cfg.listen_addr[g_cfg.nlisten_addr]))
			rcm_log("RDMANY_CM_LISTEN: '%s' is neither 'designated', 'any' nor an IP address: left out", tok);
		else
			g_cfg.nlisten_addr++;
	}
}

/* ---- addresses --------------------------------------------------------------------------------------------- */

static uint64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static uint64_t now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

static socklen_t addr_len(const struct sockaddr_storage *a)
{
	return a->ss_family == AF_INET ? sizeof(struct sockaddr_in) :
	       a->ss_family == AF_INET6 ? sizeof(struct sockaddr_in6) : 0;
}

static uint16_t addr_port(const struct sockaddr_storage *a)
{
	if (a->ss_family == AF_INET)
		return ntohs(((const struct sockaddr_in *)a)->sin_port);
	if (a->ss_family == AF_INET6)
		return ntohs(((const struct sockaddr_in6 *)a)->sin6_port);
	return 0;
}

static void addr_set_port(struct sockaddr_storage *a, uint16_t port)
{
	if (a->ss_family == AF_INET)
		((struct sockaddr_in *)a)->sin_port = htons(port);
	else if (a->ss_family == AF_INET6)
		((struct sockaddr_in6 *)a)->sin6_port = htons(port);
}

static int addr_is_any(const struct sockaddr_storage *a)
{
	if (a->ss_family == AF_INET)
		return ((const struct sockaddr_in *)a)->sin_addr.s_addr == htonl(INADDR_ANY);
	if (a->ss_family == AF_INET6)
		return IN6_IS_ADDR_UNSPECIFIED(&((const struct sockaddr_in6 *)a)->sin6_addr);
	return 1;
}

static int addr_is_mcast(const struct sockaddr_storage *a)
{
	if (a->ss_family == AF_INET)
		return IN_MULTICAST(ntohl(((const struct sockaddr_in *)a)->sin_addr.s_addr));
	if (a->ss_family == AF_INET6)
		return IN6_IS_ADDR_MULTICAST(&((const struct sockaddr_in6 *)a)->sin6_addr);
	return 0;
}

/* The IP address (not the port) of a, as an IPv4-mapped or IPv6 address in 16 bytes. */
static void addr_ip16(const struct sockaddr_storage *a, uint8_t out[16])
{
	memset(out, 0, 16);
	if (a->ss_family == AF_INET) {
		out[10] = out[11] = 0xff;
		memcpy(out + 12, &((const struct sockaddr_in *)a)->sin_addr, 4);
	} else if (a->ss_family == AF_INET6) {
		memcpy(out, &((const struct sockaddr_in6 *)a)->sin6_addr, 16);
	}
}

static int ip16_is_v4(const uint8_t g[16])
{
	static const uint8_t pre[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
	return !memcmp(g, pre, 12);
}

static void addr_from_ip16(struct sockaddr_storage *a, const uint8_t g[16], uint16_t port)
{
	memset(a, 0, sizeof(*a));
	if (ip16_is_v4(g)) {
		struct sockaddr_in *a4 = (struct sockaddr_in *)a;

		a4->sin_family = AF_INET;
		memcpy(&a4->sin_addr, g + 12, 4);
		a4->sin_port = htons(port);
	} else {
		struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)a;

		a6->sin6_family = AF_INET6;
		memcpy(&a6->sin6_addr, g, 16);
		a6->sin6_port = htons(port);
	}
#ifdef __APPLE__
	a->ss_len = (uint8_t)addr_len(a);
#endif
}

static int addr_same_ip(const struct sockaddr_storage *a, const struct sockaddr_storage *b)
{
	uint8_t x[16], y[16];

	addr_ip16(a, x);
	addr_ip16(b, y);
	return !memcmp(x, y, 16);
}

static const char *addr_str(const struct sockaddr_storage *a, char *buf, size_t n)
{
	char ip[INET6_ADDRSTRLEN] = "?";

	if (a->ss_family == AF_INET)
		inet_ntop(AF_INET, &((const struct sockaddr_in *)a)->sin_addr, ip, sizeof(ip));
	else if (a->ss_family == AF_INET6)
		inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)a)->sin6_addr, ip, sizeof(ip));
	snprintf(buf, n, a->ss_family == AF_INET6 ? "[%s]:%u" : "%s:%u", ip, addr_port(a));
	return buf;
}

/* Is the IP address of a assigned to an interface of this host? */
static int addr_is_local(const struct sockaddr_storage *a)
{
	struct ifaddrs *ifa, *i;
	int found = 0;

	if (getifaddrs(&ifa))
		return 0;
	for (i = ifa; i && !found; i = i->ifa_next) {
		struct sockaddr_storage s;

		if (!i->ifa_addr || (i->ifa_addr->sa_family != AF_INET && i->ifa_addr->sa_family != AF_INET6))
			continue;
		memset(&s, 0, sizeof(s));
		memcpy(&s, i->ifa_addr, i->ifa_addr->sa_family == AF_INET ? sizeof(struct sockaddr_in) :
		       sizeof(struct sockaddr_in6));
		found = addr_same_ip(&s, a);
	}
	freeifaddrs(ifa);
	return found;
}

/* The source address this host's routing would pick toward dst (a connected UDP socket's own address). */
static int route_source(const struct sockaddr_storage *dst, struct sockaddr_storage *src)
{
	struct sockaddr_storage d = *dst;
	socklen_t len = sizeof(*src);
	int fd = socket(d.ss_family, SOCK_DGRAM, 0), ret = -1;

	if (fd < 0)
		return -1;
	if (!addr_port(&d))
		addr_set_port(&d, 9);
	if (!connect(fd, (struct sockaddr *)&d, addr_len(&d)) && !getsockname(fd, (struct sockaddr *)src, &len))
		ret = 0;
	close(fd);
	return ret;
}

/* ---- devices ----------------------------------------------------------------------------------------------- */

struct rcm_dev {
	struct ibv_device *ibdev;
	struct ibv_context *ctx;
	struct rcm_facts facts;
	uint64_t guid;		/* big-endian, as librdmacm finds it */
	int index;
	/* refreshed by dev_refresh() */
	int active;
	uint16_t lid;
	uint8_t mtu;		/* enum ibv_mtu */
	uint8_t gid[RCM_NGID][16];
	uint8_t max_rd_atom, max_init_rd_atom;
};

static struct rcm_dev g_devs[RCM_MAX_DEVS];
static int g_ndevs = -1;	/* -1: not looked yet */

static void dev_refresh(struct rcm_dev *d)
{
	struct ibv_port_attr pa;
	struct ibv_device_attr da;
	int n;

	memset(&pa, 0, sizeof(pa));
	d->active = !ibv_query_port(d->ctx, 1, &pa) && pa.state == IBV_PORT_ACTIVE;
	d->lid = pa.lid;
	d->mtu = pa.active_mtu ? (uint8_t)pa.active_mtu : IBV_MTU_4096;
	n = pa.gid_tbl_len < RCM_NGID ? pa.gid_tbl_len : RCM_NGID;
	memset(d->gid, 0, sizeof(d->gid));
	for (int i = 0; i < n; i++) {
		union ibv_gid g;

		if (!ibv_query_gid(d->ctx, 1, i, &g))
			memcpy(d->gid[i], g.raw, 16);
	}
	memset(&da, 0, sizeof(da));
	if (!ibv_query_device(d->ctx, &da)) {
		d->max_rd_atom = (uint8_t)(da.max_qp_rd_atom > 255 ? 255 : da.max_qp_rd_atom);
		d->max_init_rd_atom = (uint8_t)(da.max_qp_init_rd_atom > 255 ? 255 : da.max_qp_init_rd_atom);
	}
}

/* RDMANY_TEST_CM_NO_DEVICES_LINE=1 (testing builds only): devs_init says nothing when RDMANY_CM_DEVICES selects no
 * device; for the run of cm-devices-line-absent that must fail */
static int cm_test_no_devices_line(void)
{
#ifdef RDMANY_TESTING
	const char *v = getenv("RDMANY_TEST_CM_NO_DEVICES_LINE");

	return v && *v && atoi(v);
#else
	return 0;
#endif
}

/* Our devices, once (g_lock held). */
static void devs_init(void)
{
	struct ibv_device **list;
	char here[512] = "";	/* this project's devices here, by name, for the line of a selection that took none */
	int n = 0, named = 0;

	if (g_ndevs >= 0)
		return;
	g_ndevs = 0;
	list = ibv_get_device_list(&n);
	if (!list)
		n = 0;	/* no device list: nothing selected (the line below, if a selection was asked for) */
	for (int i = 0; i < n && g_ndevs < RCM_MAX_DEVS; i++) {
		struct rcm_dev *d = &g_devs[g_ndevs];
		struct ibv_context *ctx;
		char key[80];

		/* RDMANY_CM_DEVICES: a device it does not name is not opened at all; nor is a device that is not this
		 * project's (another vendor's), which the seam tells without opening it */
		snprintf(key, sizeof(key), ",%s,", ibv_get_device_name(list[i]));
		if (g_cfg.devices[0] && !strstr(g_cfg.devices, key))
			continue;
		if (!rcm_sys_ours(list[i]))
			continue;
		named++;
		ctx = ibv_open_device(list[i]);
		if (!ctx)
			continue;
		memset(d, 0, sizeof(*d));
		if (rcm_sys_facts(list[i], ctx, &d->facts)) {
			ibv_close_device(ctx);
			continue;
		}
		d->ibdev = list[i];
		d->ctx = ctx;
		d->guid = rcm_sys_guid(list[i], ctx);
		d->index = rcm_sys_index(list[i]);
		dev_refresh(d);
		DBG("device %s: key %s, end %u, %s", ibv_get_device_name(list[i]), d->facts.key, d->facts.end,
		    d->active ? "active" : "not active");
		g_ndevs++;
	}
	/* the list stays: the contexts hold its devices */
	/* RDMANY_CM_DEVICES that selects none of this project's devices here: one line, once per process (devs_init runs
	 * once), not under RDMANY_QUIET (what the user asked for did not happen), and not for each name it lacks (a
	 * job-wide list may name devices that one host has not). A name written down earlier may have changed: on a Mac,
	 * the names of the domain UUIDs' map (RDMANY_DEVICE_NAMES) change at each restart; on Linux, a module reload may
	 * name a device otherwise. */
	if (g_cfg.devices[0] && !named && !cm_test_no_devices_line()) {
		for (int i = 0; i < n; i++)
			if (rcm_sys_ours(list[i]))
				snprintf(here + strlen(here), sizeof(here) - strlen(here), "%s%s", here[0] ? ", " : "",
					 ibv_get_device_name(list[i]));
		rcm_log("RDMANY_CM_DEVICES=%.*s names no device of this project's that is here (this project's devices "
			"here: %s); a Mac's UUID-map names (RDMANY_DEVICE_NAMES) change at a restart; a module reload may "
			"rename a Linux device", (int)strlen(g_cfg.devices) - 2, g_cfg.devices + 1, here[0] ? here : "none");
	}
}

/* A designated address of d: an IPv4-mapped GID (index 1 to 3) that is an address of this host. */
static int dev_designated(const struct rcm_dev *d, int i, struct sockaddr_storage *out)
{
	if (i < 1 || i >= RCM_NGID || !ip16_is_v4(d->gid[i]) || !memcmp(d->gid[i] + 12, "\0\0\0\0", 4))
		return 0;
	addr_from_ip16(out, d->gid[i], 0);
	return addr_is_local(out);
}

/* The one active device whose designated addresses include a's IP, or -1 (none, or several). */
static int dev_by_designated(const struct sockaddr_storage *a)
{
	int found = -1;

	for (int k = 0; k < g_ndevs; k++) {
		struct rcm_dev *d = &g_devs[k];

		dev_refresh(d);
		if (!d->active)
			continue;
		for (int i = 1; i < RCM_NGID; i++) {
			struct sockaddr_storage s;

			if (dev_designated(d, i, &s) && addr_same_ip(&s, a)) {
				if (found >= 0 && found != k)
					return -1;
				found = k;
			}
		}
	}
	return found;
}

static int dev_count_active(int *one)
{
	int n = 0;

	for (int k = 0; k < g_ndevs; k++) {
		dev_refresh(&g_devs[k]);
		if (g_devs[k].active) {
			n++;
			*one = k;
		}
	}
	return n;
}

/* The GID index an identifier sends from: the entry equal to its bound address, else 1, else 0. */
static int dev_sgid_index(const struct rcm_dev *d, const struct sockaddr_storage *src)
{
	uint8_t ip[16];

	if (src && src->ss_family && !addr_is_any(src)) {
		addr_ip16(src, ip);
		for (int i = 0; i < RCM_NGID; i++)
			if (!memcmp(d->gid[i], ip, 16))
				return i;
	}
	static const uint8_t zero[16];
	return memcmp(d->gid[1], zero, 16) ? 1 : 0;
}

/* The GID a peer is addressed by: its entry 1 if set, else 0. */
static const uint8_t *peer_gid(const uint8_t g[RCM_NGID][16])
{
	static const uint8_t zero[16];
	return memcmp(g[1], zero, 16) ? g[1] : g[0];
}

/* ---- channels, identifiers, sessions ----------------------------------------------------------------------- */

struct rcm_event {
	struct rcm_event *next;
	struct rcm_event_resp resp;
	uint32_t owner;		/* the identifier whose count it is part of once delivered */
	uint32_t mc;		/* and the multicast group's (0: none) */
	uint64_t at;		/* when it was queued, and its byte written (now_us) */
	uint64_t seq;		/* its rank on its channel (rcm_chan.seq when queued) */
};

struct rcm_chan {
	struct rcm_chan *next;
	int fd;			/* the library's descriptor (read side) */
	int wfd;		/* the manager's (write side) */
	struct rcm_event *head, **tail;
	pthread_cond_t cond;	/* on CLOCK_MONOTONIC where the system lets a condition choose its clock */
	uint64_t seq;		/* events queued on it so far */
	int inflight;		/* commands under way on it (rdmany_ucma_write), a waiting GET_EVENT among them */
	int closing;		/* closed by the process while a command was under way: released when the last ends */
};

enum id_state {
	ST_IDLE, ST_ADDR_QUERY, ST_ADDR_RESOLVED, ST_ROUTE_RESOLVED, ST_LISTEN,
	ST_CONNECT, ST_REP_RCVD, ST_REQ_RCVD, ST_REP_SENT, ST_ESTABLISHED,
	ST_DREQ_SENT, ST_DREQ_RCVD, ST_UD_REQ, ST_UD_REQ_RCVD, ST_DONE,
};

static const char *const st_name[] = {
	"idle", "address query", "address resolved", "route resolved", "listen", "connect", "reply received",
	"request received", "reply sent", "established", "DREQ sent", "DREQ received", "datagram request",
	"datagram request received", "done",
};

struct rcm_sess;

struct rcm_mc {
	struct rcm_mc *next;
	uint32_t handle;
	uint64_t uid;
	uint32_t events_reported;
};

struct rcm_id {
	uint32_t handle;
	uint64_t uid;
	struct rcm_chan *chan;
	uint16_t ps;
	uint8_t qp_type;
	enum id_state state;
	struct sockaddr_storage src, dst;
	int bound;		/* rdma_bind_addr was called */
	int dev;		/* index in g_devs, -1: none yet */
	uint32_t events_reported;
	uint32_t qkey;
	/* the connection */
	struct rcm_sess *sess;
	uint32_t psn;
	uint32_t local_qpn, remote_qpn, remote_psn;
	uint8_t resp_res, init_depth;	/* this end's, as agreed */
	uint8_t flow_control, retry, rnr_retry, srq;
	uint8_t remote_gid[RCM_NGID][16];
	uint16_t remote_lid;
	uint8_t remote_mtu;
	uint32_t remote_comm;	/* the peer's identifier handle, from its messages */
	uint64_t deadline;	/* 0: none */
	uint64_t timewait_at;	/* when its TIMEWAIT_EXIT is due (0: none); librdmacm's synchronous
				 * rdma_disconnect waits for it, as with the kernel's manager */
	uint32_t probe_timeout;
	/* a listener */
	int lfd[RCM_MAX_LSOCK];
	int nlfd;
	/* a listener's connections beyond the handshake caps, oldest first: answered when a slot frees (a burst from
	 * one host waits instead of failing), closed after RCM_DEFER_MS */
	struct rcm_deferred {
		int fd;
		uint64_t at;
		struct sockaddr_storage peer;
	} *deferred;
	int ndeferred;
	int backlog, pending;	/* connection requests queued and not yet taken by GET_EVENT */
	uint32_t listener;	/* a child: its listener's handle (0: none) */
	int delivered;		/* a child: its CONNECT_REQUEST was handed to the application */
	struct rcm_mc *mcs;
	uint8_t pd[RCM_MAX_PRIVATE_DATA];	/* private data of the request or reply received, for the event */
	uint8_t pd_len;
};

enum sess_phase { SP_CONNECTING, SP_WAIT_CHALLENGE, SP_HELLO_SENT, SP_OPEN, SP_WAIT_HELLO, SP_WAIT_REQ, SP_CHILD };

struct rcm_sess {
	struct rcm_sess *next;
	uint64_t serial;
	int fd;
	int active;		/* this end connected (a probe or a connection) */
	int probe;		/* an active probe: stops after HELLO_REPLY */
	enum sess_phase phase;
	uint32_t id;		/* the identifier it serves (active: the connecting one; passive: the child) */
	uint32_t listener;	/* passive: the listener it came to */
	int dev;		/* the device of the cable the HELLO matched */
	uint32_t offered;	/* active: the devices its HELLO offered, by index (bit k: g_devs[k]) */
	uint8_t nonce_s[RCM_NONCE], nonce_c[RCM_NONCE];	/* the passive end's (CHALLENGE), the active end's (HELLO) */
	uint8_t in[RCM_FRAME_HDR + RCM_PAYLOAD_MAX];
	size_t inlen;
	uint8_t out[4 * (RCM_FRAME_HDR + RCM_PAYLOAD_MAX)];
	size_t outlen;
	uint64_t deadline;
	int dead;
	/* what the peer's HELLO or HELLO_REPLY said */
	uint8_t peer_gid[RCM_NGID][16];
	uint16_t peer_lid;
	uint8_t peer_mtu;
	struct sockaddr_storage peer;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rcm_chan *g_chans;
static struct rcm_id **g_ids;
static uint32_t g_nids_cap, g_next_handle = 1;
static uint32_t g_next_mc = 1;
static struct rcm_sess *g_sess;
static uint64_t g_sess_serial;
static int g_wake[2] = { -1, -1 };
static int g_thread_started;
static int (*g_reads_status)(struct ibv_qp *qp);

/*
 * The provider's rdmanydv_qp_reads_status (rdmany/include/rdmanydv.h), found once it is there: linked into the
 * program (a static one: the weak reference), or the plug-in the stock libibverbs loaded (dlopen of its name with
 * RTLD_NOLOAD, or of whichever loaded object is named librdmany-rdmav*.so), or on a Mac in the library the provider
 * is part of (dlsym). Absent: a provider without it, or none of this project's: nothing to do.
 */
#ifndef RDMANY_PROVIDER_SONAME
#define RDMANY_PROVIDER_SONAME "librdmany-rdmav59.so"
#endif
#ifndef __APPLE__
extern int rdmanydv_qp_reads_status(struct ibv_qp *qp) __attribute__((weak));

static int find_provider(struct dl_phdr_info *info, size_t size, void *data)
{
	(void)size;
	if (info->dlpi_name && strstr(info->dlpi_name, "/librdmany-rdmav")) {
		snprintf(data, PATH_MAX, "%s", info->dlpi_name);
		return 1;
	}
	return 0;
}
#endif

static int (*reads_status_fn(void))(struct ibv_qp *)
{
	int (*f)(struct ibv_qp *) = __atomic_load_n(&g_reads_status, __ATOMIC_ACQUIRE);

	if (f)
		return f;
#ifdef __APPLE__
	f = (int (*)(struct ibv_qp *))dlsym(RTLD_DEFAULT, "rdmanydv_qp_reads_status");
#else
	f = rdmanydv_qp_reads_status;
	if (!f) {
		void *h = dlopen(RDMANY_PROVIDER_SONAME, RTLD_NOW | RTLD_NOLOAD);

		if (!h) {
			char path[PATH_MAX] = "";

			dl_iterate_phdr(find_provider, path);
			if (path[0])
				h = dlopen(path, RTLD_NOW | RTLD_NOLOAD);
		}
		if (h)
			f = (int (*)(struct ibv_qp *))dlsym(h, "rdmanydv_qp_reads_status");
		/* the handle is kept: the plug-in stays loaded as long as libibverbs keeps it anyway */
	}
#endif
	if (f)
		__atomic_store_n(&g_reads_status, f, __ATOMIC_RELEASE);
	return f;
}

void rdmany_ucma_qp_made(struct ibv_qp *qp)
{
	int (*f)(struct ibv_qp *) = reads_status_fn();
	static int told;
	int ret, served = 0;

	if (!qp)
		return;
	if (!f) {
		/* a queue pair of a device this manager serves whose provider has no such function: the user's rule
		 * ("queue pairs made through the manager fail as an error") does not hold for it; say so, once */
		pthread_mutex_lock(&g_lock);
		for (int k = 0; k < g_ndevs && !served; k++)
			served = qp->context && g_devs[k].ibdev == qp->context->device;
		if (served && !told) {
			told = 1;
			rcm_log("queue pair %u: the provider's rdmanydv_qp_reads_status was not found: this queue pair, and "
				"every one made after it in this process, keeps the provider's default failure policy (the "
				"process stops when its peer is lost, unless RDMANY_ON_LINK_LOSS=error)", qp->qp_num);
		}
		pthread_mutex_unlock(&g_lock);
		if (served)
			DBG("queue pair %u: keeps the default failure policy", qp->qp_num);
		return;
	}
	ret = f(qp);
	if (ret && ret != EINVAL)	/* EINVAL: another provider's queue pair */
		rcm_log("queue pair %u: rdmanydv_qp_reads_status: %s", qp->qp_num, strerror(ret));
	else if (!ret)
		DBG("queue pair %u: its statuses are read (rdmanydv_qp_reads_status)", qp->qp_num);
}

static void wake_thread(void)
{
	char c = 1;

	if (g_wake[1] >= 0 && write(g_wake[1], &c, 1) < 0 && errno != EAGAIN)
		rcm_log("cannot wake the manager's thread: %s", strerror(errno));
}

/* A session's socket: no delay, and keep-alive, so that a peer whose host vanishes (no FIN) is noticed in about
 * 16 s and its connection ends DISCONNECTED (or its request UNREACHABLE) rather than never. */
static void sess_sockopts(int fd)
{
	int one = 1, idle = RCM_KEEPIDLE_S, intvl = RCM_KEEPINTVL_S, cnt = RCM_KEEPCNT;

	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef TCP_KEEPIDLE
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#elif defined(TCP_KEEPALIVE)
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &idle, sizeof(idle));	/* macOS: the idle time */
#endif
#ifdef TCP_KEEPINTVL
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
#endif
#ifdef TCP_KEEPCNT
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
#endif
	(void)idle;
	(void)intvl;
	(void)cnt;
}

static void set_nonblock_cloexec(int fd)
{
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

static struct rcm_chan *chan_by_fd(int fd)
{
	for (struct rcm_chan *c = g_chans; c; c = c->next)
		if (c->fd == fd)
			return c;
	return NULL;
}

/* Random bytes for the nonces, from the sources the engine's keys use: getrandom on Linux, arc4random_buf on
 * macOS, /dev/urandom failing those. 0, or -1 when there is none (the manager then refuses to answer). */
static int rcm_random_bytes(void *buf, size_t n)
{
#ifdef __APPLE__
	arc4random_buf(buf, n);
	return 0;
#else
	size_t got = 0;
	int fd;

	while (got < n) {
		ssize_t k = getrandom((uint8_t *)buf + got, n - got, 0);

		if (k < 0 && errno == EINTR)
			continue;
		if (k <= 0)
			break;
		got += (size_t)k;
	}
	if (got == n)
		return 0;
	fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	for (got = 0; got < n;) {
		ssize_t k = read(fd, (uint8_t *)buf + got, n - got);

		if (k < 0 && errno == EINTR)
			continue;
		if (k <= 0) {
			close(fd);
			return -1;
		}
		got += (size_t)k;
	}
	close(fd);
	return 0;
#endif
}

/*
 * A starting sequence number or a synthetic port, from the nonces' sources (rcm_random_bytes: the engine's keys'
 * sources). Neither protects anything today: the engine checks no sequence number, and a port only names an
 * identifier. So with no source at all (no getrandom, no /dev/urandom) the manager says so once and takes the
 * process ID and the time instead of refusing, as it must refuse a nonce.
 */
static uint32_t rcm_random(void)
{
	static int said;
	uint32_t v;

	if (!rcm_random_bytes(&v, sizeof(v)))
		return v;
	if (!said) {
		said = 1;
		rcm_log("no random source (getrandom, /dev/urandom): sequence numbers and ports from the process ID and "
			"the time");
	}
	v = (uint32_t)getpid() * 2654435761u ^ (uint32_t)now_ms();
	return v;
}

static struct rcm_id *id_get(uint32_t handle)
{
	return handle && handle < g_nids_cap ? g_ids[handle] : NULL;
}

static struct rcm_id *id_new(struct rcm_chan *chan)
{
	struct rcm_id *id;
	uint32_t h;

	if (g_next_handle >= g_nids_cap) {
		uint32_t cap = g_nids_cap ? g_nids_cap * 2 : 64;
		struct rcm_id **ids;

		if (cap > RCM_MAX_IDS)
			cap = RCM_MAX_IDS;
		/* reuse a free handle once the table is at its largest */
		if (cap == g_nids_cap) {
			for (h = 1; h < g_nids_cap && g_ids[h]; h++)
				;
			if (h == g_nids_cap) {
				errno = ENOMEM;
				return NULL;
			}
			goto have;
		}
		ids = realloc(g_ids, cap * sizeof(*ids));
		if (!ids) {
			errno = ENOMEM;
			return NULL;
		}
		memset(ids + g_nids_cap, 0, (cap - g_nids_cap) * sizeof(*ids));
		g_ids = ids;
		g_nids_cap = cap;
	}
	h = g_next_handle++;
have:
	id = calloc(1, sizeof(*id));
	if (!id) {
		errno = ENOMEM;
		return NULL;
	}
	id->handle = h;
	id->chan = chan;
	id->dev = -1;
	id->qkey = RCM_UDP_QKEY;
	id->retry = 7;
	id->rnr_retry = 7;
	id->psn = rcm_random() & 0xFFFFFF;
	g_ids[h] = id;
	return id;
}

/* ---- events ------------------------------------------------------------------------------------------------ */

static void chan_push(struct rcm_chan *c, struct rcm_event *e)
{
	char b = 1;

	if (c->wfd < 0) {	/* a closed channel (rdmany_ucma_close): its identifiers are gone, nothing is told */
		free(e);
		return;
	}
	e->next = NULL;
	e->at = now_us();
	e->seq = ++c->seq;
	*c->tail = e;
	c->tail = &e->next;
	if (write(c->wfd, &b, 1) < 0 && errno != EAGAIN)
		rcm_log("an event channel cannot be signalled: %s", strerror(errno));
	pthread_cond_broadcast(&c->cond);
}

/* One undelivered event taken off c: the byte that stands for it goes with it. */
static void chan_unlink(struct rcm_chan *c, struct rcm_event **pe)
{
	struct rcm_event *e = *pe;
	char b;

	*pe = e->next;
	if (c->tail == &e->next)
		c->tail = pe;
	if (recv(c->fd, &b, 1, MSG_DONTWAIT) < 0) {
		/* nothing to take: the count was already out of step */
	}
}

static struct rcm_event *ev_new(struct rcm_id *id, int event, int status)
{
	struct rcm_event *e = calloc(1, sizeof(*e));

	if (!e)
		return NULL;
	e->resp.uid = id->uid;
	e->resp.id = id->handle;
	e->resp.event = (uint32_t)event;
	e->resp.status = (uint32_t)status;
	e->owner = id->handle;
	return e;
}

/* conn: the connection's private data (padded to size), and the peer's queue pair and parameters */
static void ev_conn(struct rcm_event *e, struct rcm_id *id, unsigned int size)
{
	struct rcm_conn_param *p = &e->resp.param.conn;

	if (size > RCM_MAX_PRIVATE_DATA)
		size = RCM_MAX_PRIVATE_DATA;
	memcpy(p->private_data, id->pd, id->pd_len < size ? id->pd_len : size);
	p->private_data_len = (uint8_t)size;
	p->qp_num = id->remote_qpn;
	p->srq = id->srq;
	p->responder_resources = id->resp_res;
	p->initiator_depth = id->init_depth;
	p->flow_control = id->flow_control;
	p->retry_count = id->retry;
	p->rnr_retry_count = id->rnr_retry;
	p->valid = 1;
}

static void queue_event(struct rcm_id *id, struct rcm_event *e)
{
	if (!e) {
		rcm_log("out of memory: an event for identifier %u is lost", id->handle);
		return;
	}
	DBG("event %u for identifier %u (status %d)", e->resp.event, id->handle, (int)e->resp.status);
	chan_push(id->chan, e);
}

static void queue_simple(struct rcm_id *id, int event, int status)
{
	queue_event(id, ev_new(id, event, status));
}

/* ---- sessions ---------------------------------------------------------------------------------------------- */

static int g_nhandshakes;

static struct rcm_sess *sess_new(int fd, int active)
{
	struct rcm_sess *s = calloc(1, sizeof(*s));

	if (!s)
		return NULL;
	s->fd = fd;
	s->active = active;
	s->serial = ++g_sess_serial;
	s->dev = -1;
	s->next = g_sess;
	g_sess = s;
	if (!active)
		g_nhandshakes++;
	return s;
}

static void sess_close(struct rcm_sess *s)
{
	if (!s || s->dead)
		return;
	if (!s->active && (s->phase == SP_WAIT_HELLO || s->phase == SP_WAIT_REQ))
		g_nhandshakes--;
	s->dead = 1;
	if (s->fd >= 0) {
		/* what is still to be sent goes, if the socket takes it at once (a REJ, a DREP before the close) */
		if (s->outlen && send(s->fd, s->out, s->outlen, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) {
			/* the peer has gone: nothing more to tell it */
		}
		close(s->fd);
	}
	s->fd = -1;
	wake_thread();
}

/* Freed by the thread, after the sessions it polled are matched again (dead ones only); an identifier that still
 * names one (a session closed under it, by a send that could not go) forgets it. */
static void sess_reap(void)
{
	struct rcm_sess **p = &g_sess;

	while (*p) {
		if ((*p)->dead) {
			struct rcm_sess *s = *p;
			struct rcm_id *id = id_get(s->id);

			if (id && id->sess == s)
				id->sess = NULL;
			*p = s->next;
			free(s);
		} else {
			p = &(*p)->next;
		}
	}
}

static void sess_flush(struct rcm_sess *s)
{
	while (s->outlen && !s->dead) {
		ssize_t n = send(s->fd, s->out, s->outlen, MSG_NOSIGNAL | MSG_DONTWAIT);

		if (n < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
				break;
			return;	/* the reader sees the end */
		}
		memmove(s->out, s->out + n, s->outlen - (size_t)n);
		s->outlen -= (size_t)n;
	}
	if (s->outlen)
		wake_thread();	/* polled for writing */
}

/* A message: the payload built in b (whose buffer starts after a frame header's room) */
static void sess_send(struct rcm_sess *s, uint8_t type, uint8_t *frame, struct rcm_buf *b)
{
	size_t n = RCM_FRAME_HDR + b->len;

	if (s->dead)
		return;
	if (b->bad || s->outlen + n > sizeof(s->out)) {
		rcm_log("a message of type %u could not be sent (%s)", type, b->bad ? "too long" : "the peer reads nothing");
		sess_close(s);
		return;
	}
	rcm_frame(frame, type, (uint32_t)b->len);
	memcpy(s->out + s->outlen, frame, n);
	s->outlen += n;
	DBG("sent message %u (%zu bytes)", type, b->len);
	sess_flush(s);
}

#define MSG_BEGIN(fr, b) uint8_t fr[RCM_FRAME_HDR + RCM_PAYLOAD_MAX]; \
	struct rcm_buf b = { fr + RCM_FRAME_HDR, 0, RCM_PAYLOAD_MAX, 0 }

static void put_addr(struct rcm_buf *b, const struct sockaddr_storage *a)
{
	uint8_t ip[16];

	addr_ip16(a, ip);
	rcm_put16(b, addr_port(a));
	rcm_put(b, ip, 16);
}

static void get_addr(struct rcm_buf *b, struct sockaddr_storage *a)
{
	uint8_t ip[16];
	uint16_t port = rcm_get16(b);

	rcm_get(b, ip, 16);
	addr_from_ip16(a, ip, port);
}

static void put_gids(struct rcm_buf *b, const struct rcm_dev *d)
{
	rcm_put(b, d->gid, sizeof(d->gid));
	rcm_put16(b, d->lid);
	rcm_put8(b, d->mtu);
}

static void get_gids(struct rcm_buf *b, uint8_t g[RCM_NGID][16], uint16_t *lid, uint8_t *mtu)
{
	rcm_get(b, g, RCM_NGID * 16);
	*lid = rcm_get16(b);
	*mtu = rcm_get8(b);
	if (*mtu < IBV_MTU_256 || *mtu > IBV_MTU_4096)
		*mtu = IBV_MTU_4096;
}

static unsigned int pd_limit_req(uint16_t ps) { return ps == RCM_PS_IB ? RCM_REQ_PD : RCM_REQ_PD - RCM_CMA_HDR; }
static unsigned int pd_limit_sidr(uint16_t ps)
{
	return ps == RCM_PS_IB ? RCM_SIDR_REQ_PD : RCM_SIDR_REQ_PD - RCM_CMA_HDR;
}

/* HELLO: the cables this end could use toward the peer (all active ones, or the identifier's own device). */
static void send_hello(struct rcm_sess *s, struct rcm_id *id)
{
	MSG_BEGIN(fr, b);
	int n = 0;

	rcm_put16(&b, id->ps);
	rcm_put16(&b, addr_port(&id->dst));
	rcm_put32(&b, RCM_FEATURES);
	rcm_put(&b, s->nonce_c, RCM_NONCE);
	for (int k = 0; k < g_ndevs; k++)
		dev_refresh(&g_devs[k]);
	for (int k = 0; k < g_ndevs; k++)
		if ((id->dev < 0 || id->dev == k) && g_devs[k].active && n < RCM_MAX_KEYS)
			n++;
	rcm_put8(&b, (uint8_t)n);
	s->offered = 0;
	for (int k = 0, i = 0; k < g_ndevs && i < n; k++)
		if ((id->dev < 0 || id->dev == k) && g_devs[k].active) {
			uint8_t tag[RCM_TAG];

			s->offered |= 1u << k;
			rcm_hello_tag(g_devs[k].facts.key, s->nonce_s, s->nonce_c, (uint8_t)g_devs[k].facts.end, id->ps,
				      addr_port(&id->dst), tag);
			rcm_put(&b, tag, RCM_TAG);
			rcm_put8(&b, (uint8_t)g_devs[k].facts.end);
			rcm_put8(&b, (uint8_t)k);	/* this end's own number for it, sent back in the reply */
			i++;
		}
	sess_send(s, RCM_MSG_HELLO, fr, &b);
	s->phase = SP_HELLO_SENT;
}

static void send_rej(struct rcm_sess *s, uint32_t comm, uint32_t remote, uint16_t reason, const uint8_t *pd,
		     uint8_t len)
{
	MSG_BEGIN(fr, b);

	rcm_put32(&b, comm);
	rcm_put32(&b, remote);
	rcm_put16(&b, reason);
	rcm_put8(&b, len);
	rcm_put(&b, pd, len);
	sess_send(s, RCM_MSG_REJ, fr, &b);
}

static void send_short(struct rcm_sess *s, uint8_t type, uint32_t comm, uint32_t remote)
{
	MSG_BEGIN(fr, b);

	rcm_put32(&b, comm);
	rcm_put32(&b, remote);
	sess_send(s, type, fr, &b);
}

static void send_req(struct rcm_sess *s, struct rcm_id *id, const struct rcm_conn_param *cp)
{
	MSG_BEGIN(fr, b);
	int ud = id->qp_type == IBV_QPT_UD;

	rcm_put32(&b, id->handle);
	rcm_put16(&b, id->ps);
	rcm_put8(&b, id->qp_type);
	rcm_put8(&b, id->srq);
	rcm_put32(&b, id->local_qpn);
	rcm_put32(&b, id->psn);
	rcm_put8(&b, id->resp_res);
	rcm_put8(&b, id->init_depth);
	rcm_put8(&b, id->flow_control);
	rcm_put8(&b, id->retry);
	rcm_put8(&b, id->rnr_retry);
	put_addr(&b, &id->src);
	put_addr(&b, &id->dst);
	put_gids(&b, &g_devs[id->dev]);
	rcm_put8(&b, cp->private_data_len);
	rcm_put(&b, cp->private_data, cp->private_data_len);
	sess_send(s, ud ? RCM_MSG_SIDR_REQ : RCM_MSG_REQ, fr, &b);
}

/* ---- identifiers' ends ------------------------------------------------------------------------------------- */


static void id_drop_session(struct rcm_id *id)
{
	if (id->sess) {
		sess_close(id->sess);
		id->sess->id = 0;
		id->sess = NULL;
	}
}

/* An identifier's connection is over (no event here: the caller queues it). One that was connected gets its
 * TIMEWAIT_EXIT a little later. */
static void id_finish(struct rcm_id *id)
{
	int was_connected = id->state == ST_ESTABLISHED || id->state == ST_REP_RCVD || id->state == ST_REP_SENT ||
			    id->state == ST_DREQ_SENT || id->state == ST_DREQ_RCVD;

	id_drop_session(id);
	id->state = ST_DONE;
	id->deadline = 0;
	if (was_connected) {
		id->timewait_at = now_ms() + RCM_TIMEWAIT_MS;
		wake_thread();
	}
}

static void listener_close(struct rcm_id *id)
{
	for (int i = 0; i < id->nlfd; i++)
		close(id->lfd[i]);
	id->nlfd = 0;
	for (int i = 0; i < id->ndeferred; i++)
		close(id->deferred[i].fd);
	id->ndeferred = 0;
	free(id->deferred);
	id->deferred = NULL;
	wake_thread();
}

/* Undelivered events of id leave its channel (owner == handle); mc != 0: only that group's. */
static void drop_events(struct rcm_chan *c, uint32_t handle, uint32_t mc)
{
	struct rcm_event **pe = &c->head;

	while (*pe) {
		struct rcm_event *e = *pe;

		if (e->owner == handle && (!mc || e->mc == mc)) {
			chan_unlink(c, pe);
			free(e);
		} else {
			pe = &e->next;
		}
	}
}

static void id_destroy_child(struct rcm_id *c);

static void id_free(struct rcm_id *id)
{
	struct rcm_mc *m, *mn;

	if (id->state == ST_ESTABLISHED || id->state == ST_REP_SENT || id->state == ST_REP_RCVD) {
		/* a connection that goes without a word from the application: the peer is told, as the kernel does */
		if (id->sess && !id->sess->dead)
			send_short(id->sess, RCM_MSG_DREQ, id->handle, id->remote_comm);
	} else if (id->state == ST_REQ_RCVD && id->sess && !id->sess->dead) {
		send_rej(id->sess, id->handle, id->remote_comm, RCM_REJ_CONSUMER, NULL, 0);
	}
	id_drop_session(id);
	listener_close(id);
	drop_events(id->chan, id->handle, 0);
	/* a listener's requests not yet delivered: their children go too (their events went just above) */
	if (id->state == ST_LISTEN)
		for (uint32_t h = 1; h < g_nids_cap; h++)
			if (g_ids[h] && g_ids[h]->listener == id->handle && !g_ids[h]->delivered)
				id_destroy_child(g_ids[h]);
	for (m = id->mcs; m; m = mn) {
		mn = m->next;
		free(m);
	}
	g_ids[id->handle] = NULL;
	free(id);
}

static void id_destroy_child(struct rcm_id *c)
{
	struct rcm_id *l = id_get(c->listener);

	/* its CONNECT_REQUEST, if still queued, is the listener's event */
	if (l) {
		struct rcm_event **pe = &l->chan->head;

		while (*pe) {
			if ((*pe)->resp.event == RCM_EV_CONNECT_REQUEST && (*pe)->resp.id == c->handle) {
				struct rcm_event *e = *pe;

				chan_unlink(l->chan, pe);
				free(e);
				l->pending--;
			} else {
				pe = &(*pe)->next;
			}
		}
	}
	id_free(c);
}

/* ---- the active side ---------------------------------------------------------------------------------------- */

static int tcp_connect(struct rcm_id *id, struct rcm_sess **out)
{
	struct sockaddr_storage d = id->dst;
	uint16_t port = addr_port(&d);
	int fd;

	if (port > RCM_PORT_MAX) {
		rcm_log("connection-manager port %u is above %u, the highest this manager can reach (its TCP port is the "
			"port plus %u)", port, RCM_PORT_MAX, RCM_PORT_OFFSET);
		return -EADDRNOTAVAIL;
	}
	addr_set_port(&d, (uint16_t)(port + RCM_PORT_OFFSET));
	fd = socket(d.ss_family, SOCK_STREAM, 0);
	if (fd < 0)
		return -errno;
	set_nonblock_cloexec(fd);
	sess_sockopts(fd);
	if (id->bound && !addr_is_any(&id->src) && id->src.ss_family == d.ss_family) {
		struct sockaddr_storage s = id->src;

		addr_set_port(&s, 0);
		if (bind(fd, (struct sockaddr *)&s, addr_len(&s))) {
			int e = errno;

			close(fd);
			return -e;
		}
	}
	if (connect(fd, (struct sockaddr *)&d, addr_len(&d)) && errno != EINPROGRESS) {
		int e = errno;

		close(fd);
		return -e;
	}
	*out = sess_new(fd, 1);
	if (!*out) {
		close(fd);
		return -ENOMEM;
	}
	(*out)->id = id->handle;
	(*out)->phase = SP_CONNECTING;
	(*out)->peer = id->dst;
	wake_thread();
	return 0;
}

static void addr_resolved(struct rcm_id *id, int dev, const struct sockaddr_storage *src)
{
	id->dev = dev;
	if (src && src->ss_family && (!id->bound || addr_is_any(&id->src))) {
		uint16_t port = addr_port(&id->src);

		id->src = *src;
		addr_set_port(&id->src, port);
	}
	if (!addr_port(&id->src))
		addr_set_port(&id->src, (uint16_t)(32768 + (rcm_random() % (RCM_PORT_MAX - 32768))));
	id->state = ST_ADDR_RESOLVED;
	id->deadline = 0;
	queue_simple(id, RCM_EV_ADDR_RESOLVED, 0);
}

/* How a user designates an address for a cable on this system (section 25 of the engine's design notes). */
#ifdef __APPLE__
#define RCM_DESIGNATE_HOW "RDMANY_DESIGNATED=<device>=<address> in the programs' environment"
#else
#define RCM_DESIGNATE_HOW "root: echo \"1 <address>\" > /sys/class/infiniband/<device>/designated"
#endif

/* Nothing tells which of this host's n active cables leads to dst (n == 0: none is active): one line that names
 * them and what settles it. */
static void say_no_cable(const struct sockaddr_storage *dst, const char *why, int n)
{
	char a[64], names[200] = "";
	size_t len = 0;

	if (!n) {
		rcm_log("%s: %s, and no cable of this host is active", addr_str(dst, a, sizeof(a)), why);
		return;
	}
	for (int k = 0; k < g_ndevs; k++) {
		int w;

		if (!g_devs[k].active)
			continue;
		w = snprintf(names + len, sizeof(names) - len, "%s%s", len ? ", " : "", ibv_get_device_name(g_devs[k].ibdev));
		if (w < 0 || (size_t)w >= sizeof(names) - len) {
			names[len] = '\0';	/* no room for this one: the count says there are more */
			break;
		}
		len += (size_t)w;
	}
	rcm_log("%s: %s, and this host has %d active cables (%s): no way to tell which leads there. Start the listener "
		"first (the manager then asks it), or name the cable: RDMANY_CM_DEVICES=<the device> in this program's "
		"environment, or a designated address on that cable (%s)", addr_str(dst, a, sizeof(a)), why, n, names,
		RCM_DESIGNATE_HOW);
}

/* The probe could not say: the one active device, or an error. */
static void addr_fallback(struct rcm_id *id, const char *why)
{
	struct sockaddr_storage src;
	int one = -1, n = dev_count_active(&one);

	if (n == 1) {
		DBG("identifier %u: %s; the one active device is taken", id->handle, why);
		memset(&src, 0, sizeof(src));
		route_source(&id->dst, &src);
		addr_resolved(id, one, &src);
		return;
	}
	say_no_cable(&id->dst, why, n);
	id->state = ST_IDLE;
	id->deadline = 0;
	queue_simple(id, RCM_EV_ADDR_ERROR, -ENODEV);
}

/* The active side's session failed before the connection was made: what the identifier hears. */
static void active_failed(struct rcm_id *id, struct rcm_sess *s, int err)
{
	if (s->probe) {
		id->sess = NULL;
		sess_close(s);
		if (id->state == ST_ADDR_QUERY)
			addr_fallback(id, err == ECONNREFUSED ? "no listener answered" :
				      err == ECONNRESET ? "the listener closed the connection with no answer (no cable in common, "
				      "or another port space)" : strerror(err));
		return;
	}
	id_finish(id);
	if (id->qp_type == IBV_QPT_UD) {
		queue_simple(id, RCM_EV_UNREACHABLE, -err);
		return;
	}
	if (err == ECONNREFUSED)
		queue_simple(id, RCM_EV_REJECTED, RCM_REJ_INVALID_SID);
	else
		queue_simple(id, RCM_EV_UNREACHABLE, -err);
}

/* An answer that is not to be trusted (another version, a cable not offered, a proof that does not hold): the
 * listener there is not a holder of the cable's key. A probe ends ADDR_ERROR, a connection UNREACHABLE, -EPROTO. */
static void active_untrusted(struct rcm_id *id, struct rcm_sess *s, const char *why)
{
	char a[64];

	rcm_log("%s: %s", addr_str(&s->peer, a, sizeof(a)), why);
	if (s->probe) {
		id->sess = NULL;
		sess_close(s);
		id->state = ST_IDLE;
		id->deadline = 0;
		queue_simple(id, RCM_EV_ADDR_ERROR, -EPROTO);
		return;
	}
	id_finish(id);
	queue_simple(id, RCM_EV_UNREACHABLE, -EPROTO);
}

static void on_challenge(struct rcm_sess *s, struct rcm_id *id, struct rcm_buf *b)
{
	rcm_get(b, s->nonce_s, RCM_NONCE);
	if (b->bad) {
		active_untrusted(id, s, "a malformed CHALLENGE");
		return;
	}
	if (rcm_random_bytes(s->nonce_c, RCM_NONCE)) {
		rcm_log("no random source for a nonce (getrandom, /dev/urandom): the connection is not made");
		active_failed(id, s, EIO);
		return;
	}
	send_hello(s, id);
}

static void on_hello_reply(struct rcm_sess *s, struct rcm_id *id, struct rcm_buf *b)
{
	uint8_t status = rcm_get8(b), key = rcm_get8(b), end = rcm_get8(b), proof[RCM_TAG], want[RCM_TAG];

	(void)rcm_get32(b);	/* its features */
	rcm_get(b, proof, RCM_TAG);
	get_gids(b, s->peer_gid, &s->peer_lid, &s->peer_mtu);
	if (b->bad) {
		active_untrusted(id, s, "a malformed answer");
		return;
	}
	if (status == RCM_REJ_CLASS_VERSION) {
		active_untrusted(id, s, "its connection manager speaks another version");
		return;
	}
	if (status || key >= g_ndevs || !(s->offered & (1u << key)) || (id->dev >= 0 && key != id->dev) ||
	    !g_devs[key].active) {
		active_untrusted(id, s, "the answer names a cable this end did not offer, or one no longer active");
		return;
	}
	rcm_reply_proof(g_devs[key].facts.key, s->nonce_s, s->nonce_c, end, key, want);
	if (end == g_devs[key].facts.end || !rcm_equal(want, proof, RCM_TAG)) {
		active_untrusted(id, s, "the answer's proof does not hold: the listener there does not hold the cable's key");
		return;
	}
	memcpy(id->remote_gid, s->peer_gid, sizeof(id->remote_gid));
	id->remote_lid = s->peer_lid;
	id->remote_mtu = s->peer_mtu;
	s->dev = key;
	s->phase = SP_OPEN;
	if (s->probe) {
		struct sockaddr_storage local;
		socklen_t len = sizeof(local);

		memset(&local, 0, sizeof(local));
		getsockname(s->fd, (struct sockaddr *)&local, &len);
		id->sess = NULL;
		sess_close(s);
		addr_resolved(id, key, &local);
		return;
	}
	/* a connection: its request now (kept in pd until then) */
	struct rcm_conn_param cp;

	memset(&cp, 0, sizeof(cp));
	cp.private_data_len = id->pd_len;
	memcpy(cp.private_data, id->pd, id->pd_len);
	id->pd_len = 0;
	send_req(s, id, &cp);
	id->deadline = now_ms() + g_cfg.timeout_ms;
}

static void on_rep(struct rcm_sess *s, struct rcm_id *id, struct rcm_buf *b)
{
	id->remote_comm = rcm_get32(b);
	(void)rcm_get32(b);
	id->remote_qpn = rcm_get32(b) & 0xFFFFFF;
	id->remote_psn = rcm_get32(b) & 0xFFFFFF;
	uint8_t peer_resp = rcm_get8(b), peer_init = rcm_get8(b);
	/* the peer's fields at their widths in the kernel's CM: one bit, three bits, one bit */
	id->flow_control = rcm_get8(b) & 1;
	id->rnr_retry = rcm_get8(b) & 7;
	id->srq = rcm_get8(b) & 1;
	id->pd_len = rcm_get8(b);
	if (id->pd_len > RCM_REP_PD)
		b->bad = 1;
	rcm_get(b, id->pd, b->bad ? 0 : id->pd_len);
	if (b->bad || id->state != ST_CONNECT) {
		active_failed(id, s, EPROTO);
		return;
	}
	/* the kernel's swap: what the peer reads, this end initiates, and the other way round */
	id->init_depth = peer_resp < id->init_depth ? peer_resp : id->init_depth;
	id->resp_res = peer_init < id->resp_res ? peer_init : id->resp_res;
	id->state = ST_REP_RCVD;
	id->deadline = 0;
	struct rcm_event *e = ev_new(id, RCM_EV_CONNECT_RESPONSE, 0);

	if (e) {
		ev_conn(e, id, RCM_REP_PD);
		/* the event's figures are the peer's offer, as the kernel's: its initiator depth is this end's
		 * responder resources */
		e->resp.param.conn.responder_resources = peer_init;
		e->resp.param.conn.initiator_depth = peer_resp;
	}
	queue_event(id, e);
}

static void on_sidr_rep(struct rcm_sess *s, struct rcm_id *id, struct rcm_buf *b)
{
	uint16_t status = rcm_get16(b);
	uint32_t qpn = rcm_get32(b) & 0xFFFFFF, qkey = rcm_get32(b);
	uint8_t len = rcm_get8(b);

	if (len > RCM_SIDR_REP_PD)
		b->bad = 1;
	rcm_get(b, id->pd, b->bad ? 0 : len);
	if (b->bad || id->state != ST_UD_REQ) {
		active_failed(id, s, EPROTO);
		return;
	}
	id_finish(id);
	if (status) {
		queue_simple(id, RCM_EV_UNREACHABLE, status);
		return;
	}
	struct rcm_event *e = ev_new(id, RCM_EV_ESTABLISHED, 0);

	if (e) {
		struct rcm_ud_param *u = &e->resp.param.ud;
		struct rcm_dev *d = &g_devs[id->dev];

		u->qp_num = qpn;
		u->qkey = qkey;
		memcpy(u->ah_attr.dgid, peer_gid(id->remote_gid), 16);
		u->ah_attr.sgid_index = (uint8_t)dev_sgid_index(d, &id->src);
		u->ah_attr.hop_limit = 64;
		u->ah_attr.dlid = id->remote_lid;
		u->ah_attr.is_global = 1;
		u->ah_attr.port_num = 1;
		memcpy(u->private_data, id->pd, len);
		u->private_data_len = RCM_SIDR_REP_PD;
	}
	queue_event(id, e);
}

/* ---- the passive side ---------------------------------------------------------------------------------------- */

/* Handshakes refused (a HELLO that proved no cable, a frame not understood, a message out of its place), counted per
 * source: one line per source per minute at most, so that a peer cannot fill the log, and the answer is the same in
 * every case (the connection closed with no word): a probe learns nothing of why. */
static struct { uint8_t ip[16]; uint64_t since; unsigned int count; } g_refused[16];

static void refused_note(const struct sockaddr_storage *peer, const char *why)
{
	uint8_t ip[16];
	uint64_t now = now_ms();
	int k, slot = -1;
	char a[64];

	addr_ip16(peer, ip);
	for (k = 0; k < 16 && slot < 0; k++)
		if (g_refused[k].since && !memcmp(g_refused[k].ip, ip, 16))
			slot = k;
	if (slot < 0) {	/* a new source: the slot unused longest */
		slot = 0;
		for (k = 1; k < 16; k++)
			if (g_refused[k].since < g_refused[slot].since)
				slot = k;
		memcpy(g_refused[slot].ip, ip, 16);
		g_refused[slot].since = 0;
		g_refused[slot].count = 0;
	}
	g_refused[slot].count++;
	if (!g_refused[slot].since || now - g_refused[slot].since >= 60000) {
		rcm_log("%s: %u handshake%s refused and closed with no word (the last: %s)", addr_str(peer, a, sizeof(a)),
			g_refused[slot].count, g_refused[slot].count == 1 ? "" : "s", why);
		g_refused[slot].since = now;
		g_refused[slot].count = 0;
	} else {
		DBG("%s: a handshake refused: %s", addr_str(peer, a, sizeof(a)), why);
	}
}

/* a session still in its passive handshake (no connection request taken yet) */
static int sess_passive_handshake(const struct rcm_sess *s)
{
	return !s->active && (s->phase == SP_WAIT_HELLO || s->phase == SP_WAIT_REQ);
}

static void on_hello(struct rcm_sess *s, struct rcm_buf *b)
{
	struct rcm_id *l = id_get(s->listener);
	uint16_t ps = rcm_get16(b), port = rcm_get16(b);
	uint8_t n, tag[RCM_MAX_KEYS][RCM_TAG], end[RCM_MAX_KEYS], num[RCM_MAX_KEYS], key = 0;
	int dev = -1;

	(void)rcm_get32(b);
	rcm_get(b, s->nonce_c, RCM_NONCE);
	n = rcm_get8(b);
	if (n > RCM_MAX_KEYS)
		b->bad = 1;
	for (int i = 0; i < n && !b->bad; i++) {
		rcm_get(b, tag[i], RCM_TAG);
		end[i] = rcm_get8(b);
		num[i] = rcm_get8(b);
	}
	if (b->bad) {
		refused_note(&s->peer, "a malformed HELLO");
		sess_close(s);
		return;
	}
	if (l && l->state == ST_LISTEN && l->ps == ps && addr_port(&l->src) == port) {
		for (int k = 0; k < g_ndevs && dev < 0; k++) {
			struct rcm_dev *d = &g_devs[k];

			if (l->dev >= 0 && l->dev != k)
				continue;
			dev_refresh(d);
			if (!d->active)
				continue;
			for (int i = 0; i < n; i++) {
				uint8_t want[RCM_TAG];

				if (end[i] == d->facts.end)
					continue;
				rcm_hello_tag(d->facts.key, s->nonce_s, s->nonce_c, end[i], ps, port, want);
				if (rcm_equal(want, tag[i], RCM_TAG)) {
					dev = k;
					key = num[i];
					break;
				}
			}
		}
	}
	if (dev < 0) {
		/* no cable proved, or no listener of that port space: as a frame not understood */
		refused_note(&s->peer, "a HELLO that proved no cable of this host's, or another port space");
		sess_close(s);
		return;
	}
	MSG_BEGIN(fr, r);
	uint8_t proof[RCM_TAG];

	rcm_reply_proof(g_devs[dev].facts.key, s->nonce_s, s->nonce_c, (uint8_t)g_devs[dev].facts.end, key, proof);
	rcm_put8(&r, 0);
	rcm_put8(&r, key);
	rcm_put8(&r, (uint8_t)g_devs[dev].facts.end);
	rcm_put32(&r, RCM_FEATURES);
	rcm_put(&r, proof, RCM_TAG);
	put_gids(&r, &g_devs[dev]);
	sess_send(s, RCM_MSG_HELLO_REPLY, fr, &r);
	s->dev = dev;
	s->phase = SP_WAIT_REQ;
	s->deadline = now_ms() + RCM_HANDSHAKE_MS;
}

static void on_req(struct rcm_sess *s, struct rcm_buf *b, int sidr)
{
	struct rcm_id *l = id_get(s->listener), *c;
	uint32_t comm = rcm_get32(b);
	uint16_t ps = rcm_get16(b);
	uint8_t qpt = rcm_get8(b), srq = rcm_get8(b);
	uint32_t qpn = rcm_get32(b) & 0xFFFFFF, psn = rcm_get32(b) & 0xFFFFFF;
	uint8_t resp = rcm_get8(b), init = rcm_get8(b), fc = rcm_get8(b), retry = rcm_get8(b), rnr = rcm_get8(b);
	struct sockaddr_storage src, dst;
	uint8_t gid[RCM_NGID][16], mtu, len;
	uint16_t lid;

	get_addr(b, &src);
	get_addr(b, &dst);
	get_gids(b, gid, &lid, &mtu);
	len = rcm_get8(b);
	if (len > (sidr ? pd_limit_sidr(ps) : pd_limit_req(ps)))
		b->bad = 1;
	uint8_t pd[RCM_MAX_PRIVATE_DATA];

	rcm_get(b, pd, b->bad ? 0 : len);
	if (b->bad || (sidr != (qpt == IBV_QPT_UD)) || (qpt != IBV_QPT_RC && qpt != IBV_QPT_UC && qpt != IBV_QPT_UD)) {
		refused_note(&s->peer, "a malformed connection request");
		sess_close(s);
		return;
	}
	if (!l || l->state != ST_LISTEN || l->ps != ps) {
		if (sidr) {
			MSG_BEGIN(fr, r);
			rcm_put16(&r, RCM_SIDR_UNSUPPORTED);
			rcm_put32(&r, 0);
			rcm_put32(&r, 0);
			rcm_put8(&r, 0);
			sess_send(s, RCM_MSG_SIDR_REP, fr, &r);
		} else {
			send_rej(s, 0, comm, RCM_REJ_INVALID_SID, NULL, 0);
		}
		sess_close(s);
		return;
	}
	if (l->pending >= l->backlog) {
		DBG("listener %u: backlog of %d full: a request is refused", l->handle, l->backlog);
		send_rej(s, 0, comm, RCM_REJ_NO_RESOURCES, NULL, 0);
		sess_close(s);
		return;
	}
	c = id_new(l->chan);
	if (!c) {
		send_rej(s, 0, comm, RCM_REJ_NO_RESOURCES, NULL, 0);
		sess_close(s);
		return;
	}
	g_nhandshakes--;	/* the session is a connection's now */
	c->ps = l->ps;
	c->qp_type = qpt;
	c->listener = l->handle;
	c->dev = s->dev;
	c->qkey = l->qkey;
	c->state = sidr ? ST_UD_REQ_RCVD : ST_REQ_RCVD;
	c->remote_comm = comm;
	c->remote_qpn = qpn;
	c->remote_psn = psn;
	/* the peer's fields at their widths in the kernel's CM (a retry count above 7 would make a provider's
	 * modify_qp fail at RTS) */
	c->srq = srq & 1;
	c->flow_control = fc & 1;
	c->retry = retry & 7;
	c->rnr_retry = rnr & 7;
	/* the kernel's swap: the peer's responder resources are this end's initiator depth */
	c->init_depth = resp;
	c->resp_res = init;
	memcpy(c->remote_gid, gid, sizeof(gid));
	c->remote_lid = lid;
	c->remote_mtu = mtu;
	memcpy(c->pd, pd, len);
	c->pd_len = len;
	/* its own address is the one the request came to, with the listener's port; the peer's, the request's */
	{
		struct sockaddr_storage local;
		socklen_t sl = sizeof(local);

		memset(&local, 0, sizeof(local));
		getsockname(s->fd, (struct sockaddr *)&local, &sl);
		c->src = local;
		addr_set_port(&c->src, addr_port(&l->src));
		c->dst = s->peer;
		addr_set_port(&c->dst, addr_port(&src));
	}
	c->sess = s;
	s->id = c->handle;
	s->phase = SP_CHILD;
	s->deadline = 0;
	l->pending++;
	struct rcm_event *e = ev_new(l, RCM_EV_CONNECT_REQUEST, 0);

	if (e) {
		e->resp.id = c->handle;
		if (sidr) {
			struct rcm_ud_param *u = &e->resp.param.ud;
			struct rcm_dev *d = &g_devs[c->dev];

			memcpy(u->private_data, pd, len);
			u->private_data_len = (uint8_t)pd_limit_sidr(ps);
			memcpy(u->ah_attr.dgid, peer_gid(gid), 16);
			u->ah_attr.sgid_index = (uint8_t)dev_sgid_index(d, &c->src);
			u->ah_attr.hop_limit = 64;
			u->ah_attr.dlid = lid;
			u->ah_attr.is_global = 1;
			u->ah_attr.port_num = 1;
		} else {
			ev_conn(e, c, pd_limit_req(ps));
		}
	}
	queue_event(l, e);
}

static void on_rtu(struct rcm_id *id)
{
	if (id->state != ST_REP_SENT)
		return;
	id->state = ST_ESTABLISHED;
	id->deadline = 0;
	struct rcm_event *e = ev_new(id, RCM_EV_ESTABLISHED, 0);

	if (e)
		ev_conn(e, id, 0);
	queue_event(id, e);
}

static void on_rej(struct rcm_id *id, struct rcm_buf *b)
{
	uint16_t reason;
	uint8_t len;

	(void)rcm_get32(b);
	(void)rcm_get32(b);
	reason = rcm_get16(b);
	len = rcm_get8(b);
	if (len > RCM_REJ_PD)
		len = RCM_REJ_PD;
	rcm_get(b, id->pd, len);
	id->pd_len = len;
	if (id->state == ST_CONNECT || id->state == ST_REP_RCVD) {
		id_finish(id);
		struct rcm_event *e = ev_new(id, RCM_EV_REJECTED, reason);

		if (e)
			ev_conn(e, id, RCM_REJ_PD);
		queue_event(id, e);
	} else if (id->state == ST_REP_SENT || id->state == ST_REQ_RCVD) {
		/* the active end gave up on a request this end had answered (or not yet) */
		int st = id->state;

		id_finish(id);
		if (st == ST_REP_SENT)
			queue_simple(id, RCM_EV_REJECTED, reason);
	}
}

static void on_dreq(struct rcm_id *id, struct rcm_sess *s)
{
	switch (id->state) {
	case ST_ESTABLISHED:
	case ST_REP_SENT:
	case ST_REP_RCVD:
		id->state = ST_DREQ_RCVD;
		id->deadline = 0;
		queue_simple(id, RCM_EV_DISCONNECTED, 0);
		break;
	case ST_DREQ_SENT:
		/* both ends at once: each answers the other's */
		send_short(s, RCM_MSG_DREP, id->handle, id->remote_comm);
		id_finish(id);
		queue_simple(id, RCM_EV_DISCONNECTED, 0);
		break;
	default:
		break;
	}
}

static void on_drep(struct rcm_id *id)
{
	if (id->state != ST_DREQ_SENT)
		return;
	id_finish(id);
	queue_simple(id, RCM_EV_DISCONNECTED, 0);
}

/* The peer's end of a session that served a connection (EOF or error): what the identifier hears. */
static void conn_session_lost(struct rcm_id *id, struct rcm_sess *s, int err)
{
	switch (id->state) {
	case ST_CONNECT:
	case ST_UD_REQ:
		active_failed(id, s, err ? err : ECONNRESET);
		return;
	case ST_ADDR_QUERY:
		active_failed(id, s, err ? err : ECONNRESET);
		return;
	case ST_ESTABLISHED:
	case ST_REP_RCVD:
	case ST_DREQ_SENT:
		DBG("identifier %u: the peer's connection manager closed the session", id->handle);
		id_finish(id);
		queue_simple(id, RCM_EV_DISCONNECTED, 0);
		return;
	case ST_REP_SENT:
		id_finish(id);
		queue_simple(id, RCM_EV_UNREACHABLE, -ECONNRESET);
		return;
	default:
		/* a request received and not answered (its ACCEPT will fail), a DREQ received, done: the session
		 * simply ends */
		id_drop_session(id);
		if (id->state == ST_DREQ_RCVD)
			id->state = ST_DONE;
		return;
	}
}

/* ---- the thread ---------------------------------------------------------------------------------------------- */

static void sess_message(struct rcm_sess *s, uint8_t type, uint8_t *payload, uint32_t len)
{
	struct rcm_buf b = { payload, 0, len, 0 };
	struct rcm_id *id = id_get(s->id);
	char a[64];

	DBG("received message %u (%u bytes) from %s", type, len, addr_str(&s->peer, a, sizeof(a)));
	if (!s->active && s->phase == SP_WAIT_HELLO) {
		if (type != RCM_MSG_HELLO)
			goto unexpected;
		on_hello(s, &b);
		return;
	}
	if (!s->active && s->phase == SP_WAIT_REQ) {
		if (type == RCM_MSG_REQ || type == RCM_MSG_SIDR_REQ)
			on_req(s, &b, type == RCM_MSG_SIDR_REQ);
		else
			goto unexpected;
		return;
	}
	if (!id)
		return;	/* its identifier went: the session is closing */
	if (s->active && s->phase == SP_WAIT_CHALLENGE) {
		if (type != RCM_MSG_CHALLENGE)
			goto unexpected;
		on_challenge(s, id, &b);
		return;
	}
	if (s->active && s->phase == SP_HELLO_SENT) {
		if (type != RCM_MSG_HELLO_REPLY)
			goto unexpected;
		on_hello_reply(s, id, &b);
		return;
	}
	switch (type) {
	case RCM_MSG_REP:
		if (!s->active)
			goto unexpected;
		on_rep(s, id, &b);
		return;
	case RCM_MSG_SIDR_REP:
		if (!s->active)
			goto unexpected;
		on_sidr_rep(s, id, &b);
		return;
	case RCM_MSG_RTU:
		if (s->active)
			goto unexpected;
		on_rtu(id);
		return;
	case RCM_MSG_REJ:
		on_rej(id, &b);
		return;
	case RCM_MSG_DREQ:
		on_dreq(id, s);
		return;
	case RCM_MSG_DREP:
		on_drep(id);
		return;
	default:
		goto unexpected;
	}
unexpected:
	if (sess_passive_handshake(s))
		refused_note(&s->peer, "a message out of its place");
	else
		rcm_log("%s: message %u was not expected there: the connection is closed",
			addr_str(&s->peer, a, sizeof(a)), type);
	if (id && id->sess == s)
		conn_session_lost(id, s, EPROTO);
	else
		sess_close(s);
}

/* Reads what the session has; the messages complete in it are handled. */
static void sess_read(struct rcm_sess *s)
{
	for (;;) {
		ssize_t n;
		uint8_t type;
		uint32_t len;
		size_t want = RCM_FRAME_HDR;

		if (s->dead)
			return;
		if (s->inlen >= RCM_FRAME_HDR) {
			int r = rcm_unframe(s->in, &type, &len);

			if (r) {
				char a[64];
				struct rcm_id *id = id_get(s->id);

				if (sess_passive_handshake(s))
					refused_note(&s->peer, r == -2 ? "another version of the protocol" :
						     "a frame of another protocol");
				else
					rcm_log("%s: %s: the connection is closed", addr_str(&s->peer, a, sizeof(a)),
						r == -2 ? "its connection manager speaks another version" : "not this protocol");
				if (r == -2 && !s->active && s->phase == SP_WAIT_HELLO) {
					MSG_BEGIN(fr, rb);
					uint8_t zero[RCM_REPLY_LEN] = { RCM_REJ_CLASS_VERSION };

					rcm_put(&rb, zero, sizeof(zero));
					sess_send(s, RCM_MSG_HELLO_REPLY, fr, &rb);
				}
				if (id && id->sess == s)
					conn_session_lost(id, s, EPROTO);
				else
					sess_close(s);
				return;
			}
			want = RCM_FRAME_HDR + len;
			if (s->inlen >= want) {
				uint8_t payload[RCM_PAYLOAD_MAX];

				memcpy(payload, s->in + RCM_FRAME_HDR, len);
				memmove(s->in, s->in + want, s->inlen - want);
				s->inlen -= want;
				sess_message(s, type, payload, len);
				continue;
			}
		}
		n = recv(s->fd, s->in + s->inlen, want - s->inlen, MSG_DONTWAIT);
		if (n > 0) {
			s->inlen += (size_t)n;
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
			return;
		/* the peer's end */
		int err = n < 0 ? errno : 0;
		struct rcm_id *id = id_get(s->id);

		if (id && id->sess == s)
			conn_session_lost(id, s, err);
		else
			sess_close(s);
		return;
	}
}

static void sess_connected(struct rcm_sess *s)
{
	struct rcm_id *id = id_get(s->id);
	int err = 0;
	socklen_t len = sizeof(err);

	if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &err, &len))
		err = errno;
	if (!id) {
		sess_close(s);
		return;
	}
	if (err) {
		DBG("identifier %u: TCP connection failed: %s", id->handle, strerror(err));
		active_failed(id, s, err);
		return;
	}
	s->phase = SP_WAIT_CHALLENGE;	/* the listener speaks first */
}

/* Handshakes under way from that source (the passive ones before their request). */
static int source_handshakes(const struct sockaddr_storage *peer)
{
	int from = 0;

	for (struct rcm_sess *o = g_sess; o; o = o->next)
		from += !o->dead && !o->active && (o->phase == SP_WAIT_HELLO || o->phase == SP_WAIT_REQ) &&
			addr_same_ip(&o->peer, peer);
	return from;
}

/* An accepted connection's handshake begins: the listener speaks first, with its challenge. */
static void listener_start(struct rcm_id *l, int fd, const struct sockaddr_storage *peer)
{
	struct rcm_sess *s;

	set_nonblock_cloexec(fd);
	sess_sockopts(fd);
	s = sess_new(fd, 0);
	if (!s) {
		close(fd);
		return;
	}
	s->listener = l->handle;
	s->phase = SP_WAIT_HELLO;
	s->peer = *peer;
	s->deadline = now_ms() + RCM_HANDSHAKE_MS;
	/* the listener speaks first: its nonce, which every tag of the HELLO must bind */
	if (rcm_random_bytes(s->nonce_s, RCM_NONCE)) {
		rcm_log("no random source for a nonce (getrandom, /dev/urandom): a connection is closed");
		sess_close(s);
		return;
	}
	{
		MSG_BEGIN(fr, b);

		rcm_put(&b, s->nonce_s, RCM_NONCE);
		sess_send(s, RCM_MSG_CHALLENGE, fr, &b);
	}
}

/* Room for one more handshake from that source: the process's cap and the source's. */
static int handshake_room(const struct sockaddr_storage *peer)
{
	return g_nhandshakes < RCM_MAX_HANDSHAKES && source_handshakes(peer) < RCM_HANDSHAKES_PER_SOURCE;
}

/* The listener's deferred connections: those that have room begin, oldest first; those waited RCM_DEFER_MS go. */
static void listener_undefer(struct rcm_id *l)
{
	uint64_t now = now_ms();
	int k = 0;

	for (int i = 0; i < l->ndeferred; i++) {
		struct rcm_deferred d = l->deferred[i];

		if (now - d.at >= RCM_DEFER_MS) {
			char a[64];

			DBG("listener %u: %s waited %d ms for a handshake slot: closed", l->handle,
			    addr_str(&d.peer, a, sizeof(a)), RCM_DEFER_MS);
			close(d.fd);
		} else if (handshake_room(&d.peer)) {
			listener_start(l, d.fd, &d.peer);
		} else {
			l->deferred[k++] = d;
		}
	}
	l->ndeferred = k;
}

static void listener_accept(struct rcm_id *l, int lfd)
{
	for (;;) {
		struct sockaddr_storage peer;
		socklen_t len = sizeof(peer);
		int fd = accept(lfd, (struct sockaddr *)&peer, &len);

		if (fd < 0)
			return;
		/* RDMANY_CM_PEERS: a source it does not name is closed before a word is said to it */
		if (g_cfg.peers_set) {
			int ok = 0;

			for (int i = 0; i < g_cfg.npeers && !ok; i++)
				ok = addr_same_ip(&g_cfg.peers[i], &peer);
			if (!ok) {
				char a[64];

				DBG("listener %u: %s is not in RDMANY_CM_PEERS: closed", l->handle, addr_str(&peer, a, sizeof(a)));
				close(fd);
				continue;
			}
		}
		/* beyond the process's handshakes, or the source's share of them: it waits, unanswered, until a slot
		 * frees (one source still may not take the process's handshakes for itself), within bounds */
		if (!handshake_room(&peer) || l->ndeferred) {
			int same = 0;
			char a[64];

			for (int i = 0; i < l->ndeferred; i++)
				same += addr_same_ip(&l->deferred[i].peer, &peer);
			if (!l->deferred)
				l->deferred = calloc(RCM_DEFER_MAX, sizeof(*l->deferred));
			if (!l->deferred || l->ndeferred >= RCM_DEFER_MAX || same >= RCM_DEFER_PER_SOURCE) {
				DBG("listener %u: no room to wait for a handshake slot (%d waiting, %d from %s): closed",
				    l->handle, l->ndeferred, same, addr_str(&peer, a, sizeof(a)));
				close(fd);
				continue;
			}
			set_nonblock_cloexec(fd);
			l->deferred[l->ndeferred++] = (struct rcm_deferred){ fd, now_ms(), peer };
			DBG("listener %u: %s waits for a handshake slot (%d waiting)", l->handle, addr_str(&peer, a, sizeof(a)),
			    l->ndeferred);
			listener_undefer(l);	/* in order: the oldest that has room begins */
			continue;
		}
		listener_start(l, fd, &peer);
	}
}

static void timers(uint64_t now)
{
	for (struct rcm_sess *s = g_sess; s; s = s->next)
		if (!s->dead && !s->active && s->deadline && now >= s->deadline &&
		    (s->phase == SP_WAIT_HELLO || s->phase == SP_WAIT_REQ)) {
			DBG("a handshake took too long: the connection is closed");
			sess_close(s);
		}
	for (uint32_t h = 1; h < g_nids_cap; h++) {
		struct rcm_id *id = g_ids[h];

		if (id && id->timewait_at && now >= id->timewait_at) {
			id->timewait_at = 0;
			queue_simple(id, RCM_EV_TIMEWAIT_EXIT, 0);
		}
		if (!id || !id->deadline || now < id->deadline)
			continue;
		id->deadline = 0;
		switch (id->state) {
		case ST_ADDR_QUERY:
			if (id->sess) {
				struct rcm_sess *s = id->sess;

				id->sess = NULL;
				sess_close(s);
			}
			addr_fallback(id, "no answer in time");
			break;
		case ST_CONNECT:
		case ST_UD_REQ:
			DBG("identifier %u: no answer within %u ms", id->handle, g_cfg.timeout_ms);
			id_finish(id);
			queue_simple(id, RCM_EV_UNREACHABLE, -ETIMEDOUT);
			break;
		case ST_REP_SENT:
			/* as the kernel's manager on a reply's time-out (IB_CM_REP_ERROR): UNREACHABLE, -ETIMEDOUT */
			DBG("identifier %u: no RTU within %u ms", id->handle, g_cfg.timeout_ms);
			id->state = ST_CONNECT;		/* (no TIMEWAIT_EXIT: it never was connected) */
			id_finish(id);
			queue_simple(id, RCM_EV_UNREACHABLE, -ETIMEDOUT);
			break;
		case ST_DREQ_SENT:
			id_finish(id);
			queue_simple(id, RCM_EV_DISCONNECTED, 0);
			break;
		default:
			break;
		}
	}
}

static void *rcm_thread(void *arg)
{
	struct pollfd *pfd = NULL;
	struct { struct rcm_sess *s; uint64_t serial; uint32_t listener; int lfd; } *map = NULL;
	size_t cap = 0;
	sigset_t all;

	(void)arg;
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, NULL);
	pthread_mutex_lock(&g_lock);
	for (;;) {
		size_t n = 0, need = 1;
		uint64_t now = now_ms(), next = now + 1000;

		sess_reap();
		for (uint32_t h = 1; h < g_nids_cap; h++) {
			struct rcm_id *id = g_ids[h];

			if (id && id->ndeferred) {
				/* connections waiting for a handshake slot: a slot may free at any session's end, and
				 * the oldest ages out; promote before building pfd[] so new sessions are polled at once */
				listener_undefer(id);
				if (id->ndeferred && now + 50 < next)
					next = now + 50;
			}
		}
		for (struct rcm_sess *s = g_sess; s; s = s->next)
			need++;
		for (uint32_t h = 1; h < g_nids_cap; h++)
			if (g_ids[h])
				need += (size_t)g_ids[h]->nlfd;
		if (need > cap) {
			cap = need * 2;
			pfd = realloc(pfd, cap * sizeof(*pfd));
			map = realloc(map, cap * sizeof(*map));
			if (!pfd || !map) {
				rcm_log("out of memory in the manager's thread");
				abort();
			}
		}
		pfd[n].fd = g_wake[0];
		pfd[n].events = POLLIN;
		map[n].s = NULL;
		map[n].lfd = -1;
		n++;
		for (struct rcm_sess *s = g_sess; s; s = s->next) {
			pfd[n].fd = s->fd;
			pfd[n].events = POLLIN | ((s->phase == SP_CONNECTING || s->outlen) ? POLLOUT : 0);
			map[n].s = s;
			map[n].serial = s->serial;
			map[n].lfd = -1;
			if (s->deadline && s->deadline < next)
				next = s->deadline;
			n++;
		}
		for (uint32_t h = 1; h < g_nids_cap; h++) {
			struct rcm_id *id = g_ids[h];

			if (!id)
				continue;
			for (int i = 0; i < id->nlfd; i++) {
				pfd[n].fd = id->lfd[i];
				pfd[n].events = POLLIN;
				map[n].s = NULL;
				map[n].listener = h;
				map[n].lfd = id->lfd[i];
				n++;
			}
			if (id->deadline && id->deadline < next)
				next = id->deadline;
			if (id->timewait_at && id->timewait_at < next)
				next = id->timewait_at;
		}
		pthread_mutex_unlock(&g_lock);
		poll(pfd, (nfds_t)n, next > now ? (int)(next - now) : 0);
		pthread_mutex_lock(&g_lock);
		if (pfd[0].revents) {
			char buf[64];

			while (read(g_wake[0], buf, sizeof(buf)) > 0)
				;
		}
		for (size_t i = 1; i < n; i++) {
			if (!pfd[i].revents)
				continue;
			if (map[i].s) {
				struct rcm_sess *s;

				/* still there, and the same one (its descriptor may have been closed and reused) */
				for (s = g_sess; s && s != map[i].s; s = s->next)
					;
				if (!s || s->serial != map[i].serial || s->dead)
					continue;
				if (s->phase == SP_CONNECTING) {
					if (pfd[i].revents & (POLLOUT | POLLERR | POLLHUP))
						sess_connected(s);
					continue;
				}
				if (pfd[i].revents & POLLOUT)
					sess_flush(s);
				if (pfd[i].revents & (POLLIN | POLLERR | POLLHUP))
					sess_read(s);
			} else {
				struct rcm_id *l = id_get(map[i].listener);
				int still = 0;

				for (int k = 0; l && k < l->nlfd; k++)
					still |= l->lfd[k] == map[i].lfd;
				if (still)
					listener_accept(l, map[i].lfd);
			}
		}
		timers(now_ms());
	}
	return NULL;
}

static void rcm_atfork_prepare(void)
{
	pthread_mutex_lock(&g_lock);
}

static void rcm_atfork_parent(void)
{
	pthread_mutex_unlock(&g_lock);
}

static void rcm_atfork_child(void)
{
	/* The manager's thread does not survive fork(): re-initialize g_lock and drop inherited state without touching
	 * malloc/free (not async-signal-safe after a multithreaded fork). Close only our wake pipe ends in the child. */
	pthread_mutex_init(&g_lock, NULL);
	if (g_wake[0] >= 0)
		close(g_wake[0]);
	if (g_wake[1] >= 0)
		close(g_wake[1]);
	g_wake[0] = g_wake[1] = -1;
	g_chans = NULL;
	g_ids = NULL;
	g_nids_cap = 0;
	g_next_handle = 1;
	g_next_mc = 1;
	g_sess = NULL;
	g_sess_serial = 0;
	g_nhandshakes = 0;
	g_thread_started = 0;
	g_ndevs = -1;
	memset(g_refused, 0, sizeof(g_refused));
}

static pthread_once_t g_atfork_once = PTHREAD_ONCE_INIT;

static void rcm_atfork_register(void)
{
	pthread_atfork(rcm_atfork_prepare, rcm_atfork_parent, rcm_atfork_child);
}

static int start_thread(void)
{
	pthread_t t;
	pthread_attr_t at;

	if (g_thread_started)
		return 0;
	pthread_once(&g_atfork_once, rcm_atfork_register);
	if (pipe(g_wake))
		return -errno;
	set_nonblock_cloexec(g_wake[0]);
	set_nonblock_cloexec(g_wake[1]);
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&t, &at, rcm_thread, NULL)) {
		pthread_attr_destroy(&at);
		close(g_wake[0]);
		close(g_wake[1]);
		g_wake[0] = g_wake[1] = -1;
		return -EAGAIN;
	}
	pthread_attr_destroy(&at);
	g_thread_started = 1;
	return 0;
}

/* ---- commands ------------------------------------------------------------------------------------------------ */

static void reply(uint64_t response, uint16_t out, const void *data, size_t size)
{
	if (response && out)
		memcpy((void *)(uintptr_t)response, data, out < size ? out : size);
}

static int cmd_create_id(struct rcm_chan *c, const struct rcm_create_id *cmd)
{
	struct rcm_create_id_resp r;
	struct rcm_id *id = id_new(c);

	if (!id)
		return -ENOMEM;
	id->uid = cmd->uid;
	id->ps = cmd->ps;
	id->qp_type = cmd->qp_type;
	if (id->ps != RCM_PS_TCP && id->ps != RCM_PS_UDP && id->ps != RCM_PS_IB && id->ps != RCM_PS_IPOIB) {
		id_free(id);
		return -EINVAL;
	}
	r.id = id->handle;
	reply(cmd->response, cmd->out, &r, sizeof(r));
	DBG("identifier %u made (port space 0x%x, type %u)", id->handle, id->ps, id->qp_type);
	return 0;
}

/*
 * The destroy's grace (RDMANY_CM_DESTROY_GRACE; on by default on macOS only). A destroy that meets an event of its
 * identifier signalled moments ago and not yet taken: another thread of the application may have seen the
 * descriptor readable and be on its way to GET_EVENT. rping's client does this: its cm_thread polls the channel and
 * an eventfd, and its main thread destroys the identifier, writes the eventfd, and joins cm_thread. The kernel's
 * manager drops an identifier's undelivered events at its destroy, as this one does below; the GET_EVENT that
 * arrives next then waits for ever on a blocking channel, with the kernel as here (the application's own race). On a
 * Mac the peer's DREP and rping's teardown take about the same time, and the woken event thread reaches GET_EVENT 70
 * to 135 us after the DREP (traced), so the window was met in 29 runs of 100.
 *
 * So, on a blocking channel, the destroy first lets such events be taken: it waits, the lock released, for the events
 * of the identifier queued before it began, at most until RCM_DESTROY_GRACE_US after the newest of those. The
 * deadline is fixed when the destroy begins: events queued during the wait are not waited for (a stream of them, a
 * listener's requests with nobody reading, cannot hold the destroy) and are dropped below, as the kernel drops events
 * queued during its destroy. An event taken in the meantime is reported to the destroy (events_reported), and
 * librdmacm's rdma_destroy_id then waits for its acknowledgement, without a bound, as for any event delivered before
 * a destroy: an order the kernel gives too, but only within microseconds. A program that holds, across the destroy,
 * a lock its event handler takes before acknowledging then waits for ever; the kernel's contract allows that deadlock
 * already, the bound makes it likelier, and RDMANY_CM_DESTROY_GRACE=0 turns the grace off. The grace narrows rping's
 * race and does not close it (a taker later than the bound still waits for ever). LEAVE_MCAST and MIGRATE_ID drop
 * undelivered events too and have the same window; they have no grace.
 *
 * The identifier, or NULL if it went meanwhile (its channel closed by another thread).
 */
static struct rcm_id *destroy_grace(struct rcm_id *id)
{
	uint32_t handle = id->handle;
	struct rcm_chan *c = id->chan;
	uint64_t t0 = now_us(), last = c->seq, newest = 0, deadline;

	if (!g_cfg.destroy_grace_us || c->fd < 0 || (fcntl(c->fd, F_GETFL) & O_NONBLOCK))
		return id;
	for (struct rcm_event *e = c->head; e; e = e->next)
		if (e->owner == handle && e->at > newest)
			newest = e->at;
	if (!newest)
		return id;
	deadline = newest + g_cfg.destroy_grace_us;
	for (;;) {
		uint64_t now = now_us();
		int pending = 0;

		for (struct rcm_event *e = c->head; e && !pending; e = e->next)
			pending = e->owner == handle && e->seq <= last;
		if (!pending || now >= deadline) {
			if (now > t0)
				DBG("identifier %u: its destroy waited %llu us for events signalled to be taken%s", handle,
				    (unsigned long long)(now - t0), pending ? " (none was)" : "");
			return id;
		}
#ifdef __APPLE__
		{
			struct timespec rel = { (time_t)((deadline - now) / 1000000), (long)((deadline - now) % 1000000) * 1000L };

			pthread_cond_timedwait_relative_np(&c->cond, &g_lock, &rel);
		}
#else
		{
			struct timespec ts;

			clock_gettime(CLOCK_MONOTONIC, &ts);	/* the condition's clock (rdmany_ucma_open) */
			ts.tv_nsec += (long)(deadline - now) * 1000L;
			ts.tv_sec += ts.tv_nsec / 1000000000L;
			ts.tv_nsec %= 1000000000L;
			pthread_cond_timedwait(&c->cond, &g_lock, &ts);
		}
#endif
		if (c->wfd < 0 || id_get(handle) != id)
			return NULL;	/* the identifier went meanwhile (a second destroy of it, an application's fault) */
	}
}

static int cmd_destroy_id(const struct rcm_destroy_id *cmd)
{
	struct rcm_destroy_id_resp r;
	struct rcm_id *id = id_get(cmd->id);

	if (!id)
		return -EINVAL;
	id = destroy_grace(id);
	if (!id)
		return -EINVAL;
	r.events_reported = id->events_reported;
	DBG("identifier %u destroyed in state '%s' (%u events reported)", id->handle, st_name[id->state],
	    r.events_reported);
	id_free(id);
	reply(cmd->response, cmd->out, &r, sizeof(r));
	return 0;
}

static int bind_addr(struct rcm_id *id, const struct sockaddr_storage *a)
{
	char s[64];

	if (a->ss_family == RCM_AF_IB || (a->ss_family != AF_INET && a->ss_family != AF_INET6))
		return -EAFNOSUPPORT;
	if (id->state != ST_IDLE || id->bound)
		return -EINVAL;
	if (addr_port(a) > RCM_PORT_MAX) {
		rcm_log("%s: connection-manager port above %u is not served (its TCP port would be the port plus %u)",
			addr_str(a, s, sizeof(s)), RCM_PORT_MAX, RCM_PORT_OFFSET);
		return -EADDRNOTAVAIL;
	}
	if (!addr_is_any(a) && !addr_is_local(a))
		return -EADDRNOTAVAIL;
	/* another identifier of this process on the same port space and port */
	if (addr_port(a))
		for (uint32_t h = 1; h < g_nids_cap; h++) {
			struct rcm_id *o = g_ids[h];

			if (o && o != id && o->bound && o->ps == id->ps && addr_port(&o->src) == addr_port(a) &&
			    !o->listener && (addr_is_any(&o->src) || addr_is_any(a) || addr_same_ip(&o->src, a)))
				return -EADDRINUSE;
		}
	id->src = *a;
	id->bound = 1;
	if (!addr_is_any(a)) {
		int d = dev_by_designated(a);

		if (d >= 0)
			id->dev = d;
	}
	DBG("identifier %u bound to %s%s", id->handle, addr_str(a, s, sizeof(s)), id->dev >= 0 ? " (a designated address)" : "");
	return 0;
}

static void path_rec(struct rcm_id *id, struct rcm_path_rec *p)
{
	struct rcm_dev *d = &g_devs[id->dev];
	static const uint8_t zero[16];

	memset(p, 0, sizeof(*p));
	memcpy(p->sgid, d->gid[dev_sgid_index(d, &id->src)], 16);
	if (memcmp(peer_gid(id->remote_gid), zero, 16))
		memcpy(p->dgid, peer_gid(id->remote_gid), 16);
	p->slid = htons(d->lid);
	p->dlid = htons(id->remote_lid);
	p->pkey = htons(0xffff);
	p->hop_limit = 64;
	p->numb_path = 1;
	p->reversible = 1;
	p->mtu = id->remote_mtu && id->remote_mtu < d->mtu ? id->remote_mtu : d->mtu;
	p->mtu_selector = 2;
	p->rate = 3;		/* "10 Gb/s": the nearest code, as the port reports */
	p->rate_selector = 2;
	p->packet_life_time = 14;
	p->packet_life_time_selector = 2;
}

static int cmd_query_route(const struct rcm_query *cmd)
{
	struct rcm_query_route_resp r;
	struct rcm_id *id = id_get(cmd->id);

	if (!id)
		return -EINVAL;
	memset(&r, 0, sizeof(r));
	memcpy(&r.src_addr, &id->src, addr_len(&id->src) <= sizeof(r.src_addr) ? addr_len(&id->src) : 0);
	memcpy(&r.dst_addr, &id->dst, addr_len(&id->dst) <= sizeof(r.dst_addr) ? addr_len(&id->dst) : 0);
	r.ibdev_index = (uint32_t)-1;
	if (id->dev >= 0) {
		struct rcm_dev *d = &g_devs[id->dev];

		r.node_guid = d->guid;
		r.port_num = 1;
		r.ibdev_index = (uint32_t)d->index;
		path_rec(id, &r.ib_route[0]);
		r.num_paths = id->state >= ST_ROUTE_RESOLVED && id->state != ST_LISTEN ? 1 : 0;
	}
	reply(cmd->response, cmd->out, &r, sizeof(r));
	return 0;
}

static int cmd_query_addr(const struct rcm_query *cmd)
{
	struct rcm_query_addr_resp r;
	struct rcm_id *id = id_get(cmd->id);

	if (!id)
		return -EINVAL;
	memset(&r, 0, sizeof(r));
	r.src_size = (uint16_t)addr_len(&id->src);
	r.dst_size = (uint16_t)addr_len(&id->dst);
	memcpy(&r.src_addr, &id->src, r.src_size);
	memcpy(&r.dst_addr, &id->dst, r.dst_size);
	r.pkey = htons(0xffff);
	r.ibdev_index = (uint32_t)-1;
	if (id->dev >= 0) {
		r.node_guid = g_devs[id->dev].guid;
		r.port_num = 1;
		r.ibdev_index = (uint32_t)g_devs[id->dev].index;
	}
	reply(cmd->response, cmd->out, &r, sizeof(r));
	return 0;
}

static int resolve(struct rcm_id *id, const struct sockaddr_storage *src, const struct sockaddr_storage *dst,
		   uint32_t timeout_ms)
{
	struct sockaddr_storage rsrc;
	int d, ret;

	if (dst->ss_family != AF_INET && dst->ss_family != AF_INET6)
		return -EAFNOSUPPORT;
	if (id->state != ST_IDLE)
		return -EINVAL;
	if (src && src->ss_family && !addr_is_any(src) && !id->bound) {
		ret = bind_addr(id, src);
		if (ret)
			return ret;
	}
	id->dst = *dst;
	devs_init();
	/* 1. bound to a designated address */
	if (id->dev >= 0) {
		addr_resolved(id, id->dev, NULL);
		return 0;
	}
	/* 2. a multicast group: the one active device (a join is local) */
	if (addr_is_mcast(dst)) {
		int one = -1, n = dev_count_active(&one);

		if (n == 1) {
			memset(&rsrc, 0, sizeof(rsrc));
			route_source(dst, &rsrc);
			addr_resolved(id, one, &rsrc);
			return 0;
		}
		say_no_cable(dst, "a multicast group (a join is local to one cable)", n);
		id->state = ST_IDLE;
		queue_simple(id, RCM_EV_ADDR_ERROR, -ENODEV);
		return 0;
	}
	/* 3. the route leaves from a designated address */
	memset(&rsrc, 0, sizeof(rsrc));
	if (!route_source(dst, &rsrc) && (d = dev_by_designated(&rsrc)) >= 0) {
		DBG("identifier %u: the route leaves from a designated address of device %d", id->handle, d);
		addr_resolved(id, d, &rsrc);
		return 0;
	}
	/* 4. ask the destination's manager which cable */
	id->state = ST_ADDR_QUERY;
	id->probe_timeout = timeout_ms ? timeout_ms : RCM_PROBE_MS;
	if (!addr_port(dst)) {
		addr_fallback(id, "the destination names no port to ask at");
		return 0;
	}
	struct rcm_sess *s = NULL;

	ret = tcp_connect(id, &s);
	if (ret) {
		addr_fallback(id, strerror(-ret));
		return 0;
	}
	s->probe = 1;
	id->sess = s;
	id->deadline = now_ms() + id->probe_timeout;
	return 0;
}

static int cmd_resolve_route(const struct rcm_resolve_route *cmd)
{
	struct rcm_id *id = id_get(cmd->id);

	if (!id)
		return -EINVAL;
	if (id->state != ST_ADDR_RESOLVED)
		return -EINVAL;
	id->state = ST_ROUTE_RESOLVED;
	queue_simple(id, RCM_EV_ROUTE_RESOLVED, 0);
	return 0;
}

static unsigned int clamp_u8(unsigned int v, unsigned int max) { return v < max ? v : max; }

static int cmd_connect(const struct rcm_connect *cmd)
{
	struct rcm_id *id = id_get(cmd->id);
	const struct rcm_conn_param *cp = &cmd->conn_param;
	int ud, ret;
	struct rcm_sess *s = NULL;

	if (!id)
		return -EINVAL;
	if (id->state != ST_ROUTE_RESOLVED || id->dev < 0)
		return -EINVAL;
	ud = id->qp_type == IBV_QPT_UD;
	if (cp->private_data_len > (ud ? pd_limit_sidr(id->ps) : pd_limit_req(id->ps)))
		return -EINVAL;
	id->srq = cp->srq & 1;
	id->resp_res = (uint8_t)clamp_u8(cp->responder_resources, g_devs[id->dev].max_rd_atom);
	id->init_depth = (uint8_t)clamp_u8(cp->initiator_depth, g_devs[id->dev].max_init_rd_atom);
	id->flow_control = cp->flow_control & 1;
	id->retry = cp->retry_count & 7;
	id->rnr_retry = cp->rnr_retry_count & 7;
	memcpy(id->pd, cp->private_data, cp->private_data_len);
	id->pd_len = cp->private_data_len;
	id->local_qpn = cp->qp_num & 0xFFFFFF;
	ret = tcp_connect(id, &s);
	if (ret == -ECONNREFUSED || ret == -ENETUNREACH || ret == -EHOSTUNREACH || ret == -ETIMEDOUT) {
		/* refused at once (a loopback address may answer so): an event, as when it is refused later */
		id->state = ud ? ST_UD_REQ : ST_CONNECT;
		id_finish(id);
		if (ret == -ECONNREFUSED && !ud)
			queue_simple(id, RCM_EV_REJECTED, RCM_REJ_INVALID_SID);
		else
			queue_simple(id, RCM_EV_UNREACHABLE, ret);
		return 0;
	}
	if (ret)
		return ret;
	id->sess = s;
	id->state = ud ? ST_UD_REQ : ST_CONNECT;
	id->deadline = now_ms() + g_cfg.timeout_ms;
	return 0;
}

static int listen_on(struct rcm_id *id, const struct sockaddr_storage *a, uint16_t *port)
{
	struct sockaddr_storage s = *a;
	int fd, one = 1;

	if (id->nlfd >= RCM_MAX_LSOCK)
		return -ENOSPC;
	for (int tries = 0; tries < 8; tries++) {
		addr_set_port(&s, *port ? (uint16_t)(*port + RCM_PORT_OFFSET) : 0);
		fd = socket(s.ss_family, SOCK_STREAM, 0);
		if (fd < 0)
			return -errno;
		set_nonblock_cloexec(fd);
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (s.ss_family == AF_INET6 && !addr_is_any(&s))
			setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
		if (bind(fd, (struct sockaddr *)&s, addr_len(&s)) || listen(fd, 128)) {
			int e = errno;

			close(fd);
			return -e;
		}
		if (!*port) {
			struct sockaddr_storage got;
			socklen_t len = sizeof(got);

			getsockname(fd, (struct sockaddr *)&got, &len);
			if (addr_port(&got) <= RCM_PORT_OFFSET) {
				close(fd);
				continue;	/* below the offset: no connection-manager port stands for it */
			}
			*port = (uint16_t)(addr_port(&got) - RCM_PORT_OFFSET);
		}
		id->lfd[id->nlfd++] = fd;
		return 0;
	}
	return -EADDRNOTAVAIL;
}

static int allowed_addrs(struct sockaddr_storage *out, int max)
{
	int n = 0;

	if (g_cfg.listen_mode == LISTEN_LIST) {
		for (int i = 0; i < g_cfg.nlisten_addr && n < max; i++)
			out[n++] = g_cfg.listen_addr[i];
		return n;
	}
	for (int k = 0; k < g_ndevs; k++) {
		dev_refresh(&g_devs[k]);
		if (!g_devs[k].active)
			continue;
		for (int i = 1; i < RCM_NGID && n < max; i++) {
			struct sockaddr_storage s;
			int dup = 0;

			if (!dev_designated(&g_devs[k], i, &s))
				continue;
			for (int j = 0; j < n; j++)
				dup |= addr_same_ip(&out[j], &s);
			if (!dup)
				out[n++] = s;
		}
	}
	return n;
}

static int cmd_listen(const struct rcm_listen *cmd)
{
	struct rcm_id *id = id_get(cmd->id);
	struct sockaddr_storage allow[RCM_MAX_LSOCK];
	uint16_t port;
	int n, ret = 0;
	char a[64];

	if (!id)
		return -EINVAL;
	if (id->state == ST_LISTEN) {
		id->backlog = cmd->backlog > 0 && cmd->backlog <= RCM_BACKLOG_MAX ? (int)cmd->backlog : RCM_BACKLOG_MAX;
		return 0;
	}
	if (id->state != ST_IDLE)
		return -EINVAL;
	devs_init();
	if (!id->bound) {
		struct sockaddr_in any = { .sin_family = AF_INET };

		memset(&id->src, 0, sizeof(id->src));
		memcpy(&id->src, &any, sizeof(any));
		id->bound = 1;
	}
	port = addr_port(&id->src);
	if (g_cfg.listen_mode == LISTEN_ANY) {
		ret = listen_on(id, &id->src, &port);
	} else {
		n = allowed_addrs(allow, RCM_MAX_LSOCK);
		if (!addr_is_any(&id->src)) {
			int ok = 0;

			for (int i = 0; i < n; i++)
				ok |= addr_same_ip(&allow[i], &id->src);
			if (!ok) {
				rcm_log("%s: not an address a listener may be reached at (RDMANY_CM_LISTEN=%s): set it as "
					"the cable's designated address, or RDMANY_CM_LISTEN=any, or name it in "
					"RDMANY_CM_LISTEN", addr_str(&id->src, a, sizeof(a)),
					g_cfg.listen_mode == LISTEN_LIST ? "a list" : "designated, the default");
				return -EADDRNOTAVAIL;
			}
			ret = listen_on(id, &id->src, &port);
		} else {
			if (!n) {
				rcm_log("no address to listen at: %s (set a designated address for a cable, or "
					"RDMANY_CM_LISTEN=any, or RDMANY_CM_LISTEN=<address>)",
					g_cfg.listen_mode == LISTEN_LIST ? "RDMANY_CM_LISTEN names none that works" :
					"no active cable has a designated address of this host");
				return -EADDRNOTAVAIL;
			}
			for (int i = 0; i < n && !ret; i++)
				if (allow[i].ss_family == id->src.ss_family || id->src.ss_family == AF_INET6)
					ret = listen_on(id, &allow[i], &port);
			if (!id->nlfd && !ret)
				ret = -EADDRNOTAVAIL;
		}
	}
	if (ret) {
		listener_close(id);
		if (ret == -EADDRINUSE)
			DBG("identifier %u: TCP port %u+%u is taken", id->handle, port, RCM_PORT_OFFSET);
		return ret;
	}
	addr_set_port(&id->src, port);
	id->backlog = cmd->backlog > 0 && cmd->backlog <= RCM_BACKLOG_MAX ? (int)cmd->backlog : RCM_BACKLOG_MAX;
	id->state = ST_LISTEN;
	wake_thread();
	DBG("identifier %u listens on %s (TCP port %u, %d socket%s)", id->handle, addr_str(&id->src, a, sizeof(a)),
	    port + RCM_PORT_OFFSET, id->nlfd, id->nlfd == 1 ? "" : "s");
	return 0;
}

static int cmd_accept(const struct rcm_accept *cmd)
{
	struct rcm_id *id = id_get(cmd->id);
	const struct rcm_conn_param *cp = &cmd->conn_param;

	if (!id)
		return -EINVAL;
	/* the active end's ACCEPT: librdmacm has moved its queue pair; the RTU goes */
	if (id->state == ST_REP_RCVD) {
		if (!id->sess || id->sess->dead)
			return -ECONNRESET;
		send_short(id->sess, RCM_MSG_RTU, id->handle, id->remote_comm);
		id->state = ST_ESTABLISHED;
		return 0;
	}
	if (cmd->uid)
		id->uid = cmd->uid;
	if (id->state == ST_UD_REQ_RCVD) {
		if (!id->sess || id->sess->dead)
			return -ECONNRESET;
		if (cp->private_data_len > RCM_SIDR_REP_PD)
			return -EINVAL;
		MSG_BEGIN(fr, b);
		rcm_put16(&b, 0);
		rcm_put32(&b, cp->qp_num & 0xFFFFFF);
		rcm_put32(&b, id->qkey);
		rcm_put8(&b, cp->private_data_len);
		rcm_put(&b, cp->private_data, cp->private_data_len);
		sess_send(id->sess, RCM_MSG_SIDR_REP, fr, &b);
		id->local_qpn = cp->qp_num & 0xFFFFFF;
		id_finish(id);
		return 0;
	}
	if (id->state != ST_REQ_RCVD)
		return -EINVAL;
	if (!id->sess || id->sess->dead)
		return -ECONNRESET;
	if (cp->private_data_len > RCM_REP_PD)
		return -EINVAL;
	id->resp_res = (uint8_t)clamp_u8(cp->valid ? cp->responder_resources : id->resp_res, g_devs[id->dev].max_rd_atom);
	id->init_depth = (uint8_t)clamp_u8(cp->valid ? cp->initiator_depth : id->init_depth,
					   g_devs[id->dev].max_init_rd_atom);
	if (cp->valid) {
		id->rnr_retry = cp->rnr_retry_count & 7;
		id->srq = cp->srq & 1;
	}
	id->local_qpn = cp->qp_num & 0xFFFFFF;
	MSG_BEGIN(fr, b);
	rcm_put32(&b, id->handle);
	rcm_put32(&b, id->remote_comm);
	rcm_put32(&b, id->local_qpn);
	rcm_put32(&b, id->psn);
	rcm_put8(&b, id->resp_res);
	rcm_put8(&b, id->init_depth);
	rcm_put8(&b, id->flow_control);
	rcm_put8(&b, id->rnr_retry);
	rcm_put8(&b, id->srq);
	rcm_put8(&b, cp->private_data_len);
	rcm_put(&b, cp->private_data, cp->private_data_len);
	sess_send(id->sess, RCM_MSG_REP, fr, &b);
	id->state = ST_REP_SENT;
	/* the RTU has as long as a request has for its answer: a requester that never confirms does not hold the
	 * queue pair (and its channel toward the peer) for ever; the application hears UNREACHABLE and destroys it */
	id->deadline = now_ms() + g_cfg.timeout_ms;
	wake_thread();		/* its poll sleeps on the deadlines it knew */
	return 0;
}

static int cmd_reject(const struct rcm_reject *cmd)
{
	struct rcm_id *id = id_get(cmd->id);
	uint8_t reason = cmd->reason ? cmd->reason : RCM_REJ_CONSUMER;

	if (!id)
		return -EINVAL;
	if (id->state == ST_UD_REQ_RCVD) {
		if (cmd->private_data_len > RCM_SIDR_REP_PD)
			return -EINVAL;
		if (id->sess && !id->sess->dead) {
			MSG_BEGIN(fr, b);
			rcm_put16(&b, 2);	/* InfiniBand's SIDR "rejected" */
			rcm_put32(&b, 0);
			rcm_put32(&b, 0);
			rcm_put8(&b, cmd->private_data_len);
			rcm_put(&b, cmd->private_data, cmd->private_data_len);
			sess_send(id->sess, RCM_MSG_SIDR_REP, fr, &b);
		}
		id_finish(id);
		return 0;
	}
	if (id->state != ST_REQ_RCVD && id->state != ST_REP_RCVD)
		return -EINVAL;
	if (cmd->private_data_len > RCM_REJ_PD)
		return -EINVAL;
	if (id->sess && !id->sess->dead)
		send_rej(id->sess, id->handle, id->remote_comm, reason, cmd->private_data, cmd->private_data_len);
	id_finish(id);
	return 0;
}

static int cmd_disconnect(const struct rcm_disconnect *cmd)
{
	struct rcm_id *id = id_get(cmd->id);

	if (!id)
		return -EINVAL;
	switch (id->state) {
	case ST_ESTABLISHED:
	case ST_REP_SENT:
	case ST_REP_RCVD:
		if (id->sess && !id->sess->dead) {
			send_short(id->sess, RCM_MSG_DREQ, id->handle, id->remote_comm);
			id->state = ST_DREQ_SENT;
			id->deadline = now_ms() + RCM_DREQ_MS;
		} else {
			id_finish(id);
			queue_simple(id, RCM_EV_DISCONNECTED, 0);
		}
		return 0;
	case ST_DREQ_RCVD:
		if (id->sess && !id->sess->dead)
			send_short(id->sess, RCM_MSG_DREP, id->handle, id->remote_comm);
		id_finish(id);
		return 0;
	case ST_DONE:
		/* already over (the peer went): a synchronous caller waits for an event, which it gets */
		if (!id->timewait_at && id->local_qpn) {
			id->timewait_at = now_ms() + RCM_TIMEWAIT_MS;
			wake_thread();
		}
		return 0;
	case ST_DREQ_SENT:
	case ST_CONNECT:
	case ST_REQ_RCVD:
		return 0;
	default:
		return -EINVAL;
	}
}

static int cmd_init_qp_attr(const struct rcm_init_qp_attr *cmd)
{
	struct rcm_id *id = id_get(cmd->id);
	struct rcm_qp_attr r;
	struct rcm_dev *d;

	if (!id)
		return -EINVAL;
	if (id->dev < 0)
		return -EINVAL;
	d = &g_devs[id->dev];
	memset(&r, 0, sizeof(r));
	r.qp_state = cmd->qp_state;
	r.port_num = 1;
	if (id->qp_type == IBV_QPT_UD) {
		switch (cmd->qp_state) {
		case IBV_QPS_INIT:
			r.qp_attr_mask = IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_QKEY;
			r.qkey = id->qkey;
			break;
		case IBV_QPS_RTR:
			r.qp_attr_mask = IBV_QP_STATE;
			break;
		case IBV_QPS_RTS:
			r.qp_attr_mask = IBV_QP_STATE | IBV_QP_SQ_PSN;
			r.sq_psn = id->psn;
			break;
		default:
			return -EINVAL;
		}
		reply(cmd->response, cmd->out, &r, sizeof(r));
		return 0;
	}
	switch (cmd->qp_state) {
	case IBV_QPS_INIT:
		r.qp_attr_mask = IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS;
		r.qp_access_flags = IBV_ACCESS_REMOTE_WRITE | (id->qp_type == IBV_QPT_RC ? IBV_ACCESS_REMOTE_READ : 0);
		break;
	case IBV_QPS_RTR:
		/* the peer's queue pair is known once a request (passive) or a reply (active) came */
		if (id->state != ST_REQ_RCVD && id->state != ST_REP_RCVD && id->state != ST_REP_SENT &&
		    id->state != ST_ESTABLISHED)
			return -EINVAL;
		r.qp_attr_mask = IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN;
		r.path_mtu = id->remote_mtu && id->remote_mtu < d->mtu ? id->remote_mtu : d->mtu;
		r.dest_qp_num = id->remote_qpn;
		r.rq_psn = id->remote_psn;
		memcpy(r.ah_attr.dgid, peer_gid(id->remote_gid), 16);
		r.ah_attr.sgid_index = (uint8_t)dev_sgid_index(d, &id->src);
		r.ah_attr.hop_limit = 64;
		r.ah_attr.dlid = id->remote_lid;
		r.ah_attr.is_global = 1;
		r.ah_attr.port_num = 1;
		if (id->qp_type == IBV_QPT_RC) {
			r.qp_attr_mask |= IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER;
			r.max_dest_rd_atomic = id->resp_res;
			r.min_rnr_timer = 12;
		}
		break;
	case IBV_QPS_RTS:
		r.qp_attr_mask = IBV_QP_STATE | IBV_QP_SQ_PSN;
		r.sq_psn = id->psn;
		if (id->qp_type == IBV_QPT_RC) {
			r.qp_attr_mask |= IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_MAX_QP_RD_ATOMIC;
			r.timeout = 14;
			r.retry_cnt = id->retry;
			r.rnr_retry = id->rnr_retry;
			r.max_rd_atomic = id->init_depth;
		}
		break;
	default:
		return -EINVAL;
	}
	reply(cmd->response, cmd->out, &r, sizeof(r));
	return 0;
}

static int cmd_get_event(struct rcm_chan *c, const struct rcm_get_event *cmd)
{
	struct rcm_event *e;
	struct rcm_id *id;
	char b;

	for (;;) {
		if (c->head)
			break;
		if (fcntl(c->fd, F_GETFL) & O_NONBLOCK)
			return -EAGAIN;
		pthread_cond_wait(&c->cond, &g_lock);
		/* a close of the channel meanwhile does not end the wait (rdmany_ucma_close): as with the kernel's ucma,
		 * whose write() holds the file, the channel lives on until this command returns, and an event may still
		 * come to it */
		if (c->wfd < 0)
			return -EBADF;	/* released: cannot happen while this command is under way */
	}
	e = c->head;
	c->head = e->next;
	if (!c->head)
		c->tail = &c->head;
	if (recv(c->fd, &b, 1, MSG_DONTWAIT) < 0) {
		/* its byte: always there, written with the event */
	}
	if ((id = id_get(e->owner))) {
		id->events_reported++;
		if (e->resp.event == RCM_EV_CONNECT_REQUEST) {
			struct rcm_id *child = id_get(e->resp.id);

			id->pending--;
			if (child)
				child->delivered = 1;
		}
		if (e->mc)
			for (struct rcm_mc *m = id->mcs; m; m = m->next)
				if (m->handle == e->mc)
					m->events_reported++;
	}
	reply(cmd->response, cmd->out, &e->resp, sizeof(e->resp));
	free(e);
	pthread_cond_broadcast(&c->cond);	/* a destroy may wait for this event to be taken (destroy_grace) */
	return 0;
}

static int cmd_set_option(const struct rcm_set_option *cmd)
{
	struct rcm_id *id = id_get(cmd->id);

	if (!id)
		return -EINVAL;
	/* the type of service, address reuse, IPv6 only, the acknowledgement time-out, an InfiniBand path: taken,
	 * and nothing they would set exists here */
	if (cmd->optlen > 4096)
		return -EINVAL;
	DBG("identifier %u: option %u/%u taken, without effect", id->handle, cmd->level, cmd->optname);
	return 0;
}

static int join(struct rcm_id *id, uint64_t uid, const struct sockaddr_storage *a, uint64_t response, uint16_t out)
{
	struct rcm_create_id_resp r;
	struct rcm_mc *m;
	struct rcm_event *e;

	if (id->dev < 0 || (a->ss_family != AF_INET && a->ss_family != AF_INET6) || !addr_is_mcast(a))
		return -EINVAL;
	m = calloc(1, sizeof(*m));
	if (!m)
		return -ENOMEM;
	m->handle = g_next_mc++;
	m->uid = uid;
	m->next = id->mcs;
	id->mcs = m;
	r.id = m->handle;
	reply(response, out, &r, sizeof(r));
	e = ev_new(id, RCM_EV_MULTICAST_JOIN, 0);
	if (e) {
		struct rcm_ud_param *u = &e->resp.param.ud;
		struct rcm_dev *d = &g_devs[id->dev];

		e->resp.uid = uid;
		e->resp.id = m->handle;
		e->mc = m->handle;
		/* the group's GID: RoCE v1's form for an IPv4 group (ff0e::ffff:a.b.c.d), an IPv6 group as it is */
		if (a->ss_family == AF_INET) {
			u->ah_attr.dgid[0] = 0xff;
			u->ah_attr.dgid[1] = 0x0e;
			u->ah_attr.dgid[10] = 0xff;
			u->ah_attr.dgid[11] = 0xff;
			memcpy(u->ah_attr.dgid + 12, &((const struct sockaddr_in *)a)->sin_addr, 4);
		} else {
			memcpy(u->ah_attr.dgid, &((const struct sockaddr_in6 *)a)->sin6_addr, 16);
		}
		u->ah_attr.sgid_index = (uint8_t)dev_sgid_index(d, &id->src);
		u->ah_attr.hop_limit = 1;
		u->ah_attr.is_global = 1;
		u->ah_attr.port_num = 1;
		u->qp_num = 0xFFFFFF;
		u->qkey = id->qkey;
	}
	queue_event(id, e);
	return 0;
}

static int cmd_leave(const struct rcm_destroy_id *cmd)
{
	struct rcm_destroy_id_resp r;

	for (uint32_t h = 1; h < g_nids_cap; h++) {
		struct rcm_id *id = g_ids[h];
		struct rcm_mc **pm;

		if (!id)
			continue;
		for (pm = &id->mcs; *pm; pm = &(*pm)->next)
			if ((*pm)->handle == cmd->id) {
				struct rcm_mc *m = *pm;

				r.events_reported = m->events_reported;
				drop_events(id->chan, id->handle, m->handle);
				*pm = m->next;
				free(m);
				reply(cmd->response, cmd->out, &r, sizeof(r));
				return 0;
			}
	}
	return -EINVAL;
}

static int cmd_migrate(struct rcm_chan *to, const struct rcm_migrate_id *cmd)
{
	struct rcm_migrate_resp r;
	struct rcm_id *id = id_get(cmd->id);
	struct rcm_chan *from;
	struct rcm_event **pe;

	if (!id)
		return -EINVAL;
	from = id->chan;
	if (from != to) {
		/* its undelivered events go with it, in their order */
		for (pe = &from->head; *pe;) {
			struct rcm_event *e = *pe;

			if (e->owner == id->handle) {
				chan_unlink(from, pe);
				chan_push(to, e);
			} else {
				pe = &e->next;
			}
		}
		id->chan = to;
	}
	r.events_reported = id->events_reported;
	reply(cmd->response, cmd->out, &r, sizeof(r));
	return 0;
}

/* ---- the entry points ---------------------------------------------------------------------------------------- */

int rdmany_ucma_open(void)
{
	struct rcm_chan *c;
	int sv[2], ret;

	pthread_once(&g_cfg_once, cfg_init);
	if (g_cfg.off) {
		static int told;

		if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
			rcm_log("RDMANY_CM=0: the connection manager is off: no event channel (ENODEV)");
		errno = ENODEV;
		return -1;
	}
	if (g_cfg.routed) {
		/* a routed process takes a queue pair's node from the destination of its ready-to-receive, which the
		 * manager would fill from the peer's own word: not served until routed peers are designed */
		static int told;

		if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
			rcm_log("RDMANY_NODE=%u: routed peers are not served through librdmacm: no event channel (ENODEV)",
				g_cfg.routed);
		errno = ENODEV;
		return -1;
	}
	pthread_mutex_lock(&g_lock);
	devs_init();
	if (!g_ndevs) {
		pthread_mutex_unlock(&g_lock);
		errno = ENODEV;
		return -1;
	}
	ret = start_thread();
	if (ret) {
		pthread_mutex_unlock(&g_lock);
		errno = -ret;
		return -1;
	}
	c = calloc(1, sizeof(*c));
	if (!c || socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) {
		free(c);
		pthread_mutex_unlock(&g_lock);
		errno = ENOMEM;
		return -1;
	}
	fcntl(sv[0], F_SETFD, FD_CLOEXEC);
	set_nonblock_cloexec(sv[1]);
	c->fd = sv[0];
	c->wfd = sv[1];
	c->tail = &c->head;
#ifdef __APPLE__
	pthread_cond_init(&c->cond, NULL);	/* destroy_grace waits with pthread_cond_timedwait_relative_np */
#else
	{
		pthread_condattr_t ca;

		pthread_condattr_init(&ca);
		pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);	/* a step of the wall clock does not move destroy_grace's bound */
		pthread_cond_init(&c->cond, &ca);
		pthread_condattr_destroy(&ca);
	}
#endif
	c->next = g_chans;
	g_chans = c;
	pthread_mutex_unlock(&g_lock);
	return c->fd;
}

/* A channel's end (g_lock held, the channel no longer in g_chans): its identifiers go with it, as the kernel's
 * release of the manager's file destroys every identifier of the file: a peer hears the end of a connection, a
 * listener stops, and no event is ever written into the descriptor, which the process may reuse once closed. */
static void chan_release(struct rcm_chan *c)
{
	for (uint32_t h = 1; h < g_nids_cap; h++)
		if (g_ids[h] && g_ids[h]->chan == c)
			id_free(g_ids[h]);
	while (c->head) {
		struct rcm_event *e = c->head;

		c->head = e->next;
		free(e);
	}
	c->tail = &c->head;
	pthread_cond_broadcast(&c->cond);
	close(c->wfd);
	close(c->fd);
	c->wfd = c->fd = -1;
	/* a command that held it has returned by now; the memory is not freed all the same (a pointer to it may still be
	 * on a stack that has not yet looked) */
}

/*
 * The process closes an event channel (librdmacm's rdma_destroy_event_channel, its only close() of the descriptor).
 * With nothing under way on it, the channel ends now. While another thread's command is under way on it, as a
 * GET_EVENT that waits for an event, or a destroy in its grace, the channel ends when the last such command returns:
 * the kernel's ucma behaves so, since a write() in progress holds the file and its release runs only at its end. A
 * GET_EVENT waiting at the close therefore goes on waiting, and an event that comes to one of the channel's
 * identifiers meanwhile is given to it; programs are written against that (rdma-core's cmtime destroys its channel
 * under its event thread's blocked read, then returns 0; a read that returned an error made it exit 1). The
 * descriptor's number is given back at once, as close() does.
 */
int rdmany_ucma_close(int fd)
{
	struct rcm_chan **pc, *c;

	pthread_mutex_lock(&g_lock);
	for (pc = &g_chans; *pc && (*pc)->fd != fd; pc = &(*pc)->next)
		;
	if (!(c = *pc)) {
		pthread_mutex_unlock(&g_lock);
		return close(fd);
	}
	*pc = c->next;		/* never found by its number again */
	if (c->inflight) {
		int keep = fcntl(c->fd, F_DUPFD_CLOEXEC, 0);

		if (keep >= 0) {
			close(c->fd);	/* the number goes back to the process; the socket stays under another */
			c->fd = keep;
		} else {
			DBG("a closed event channel's descriptor could not be duplicated (%s): its number stays taken until the "
			    "channel ends", strerror(errno));
		}
		c->closing = 1;
		DBG("an event channel is closed while %d command%s under way on it: it ends with the last", c->inflight,
		    c->inflight == 1 ? " is" : "s are");
		pthread_mutex_unlock(&g_lock);
		return 0;
	}
	chan_release(c);
	pthread_mutex_unlock(&g_lock);
	return 0;
}

#define NEED(type) do { if (len < sizeof(type)) { ret = -EINVAL; goto out; } } while (0)

ssize_t rdmany_ucma_write(int fd, const void *buf, size_t len)
{
	const struct rcm_hdr *h = buf;
	struct rcm_chan *c;
	int ret = -ENOSYS;

	pthread_mutex_lock(&g_lock);
	c = chan_by_fd(fd);
	if (!c) {
		pthread_mutex_unlock(&g_lock);
		return write(fd, buf, len);
	}
	c->inflight++;		/* a close meanwhile waits for this command's end (rdmany_ucma_close) */
	if (len < sizeof(*h)) {
		ret = -EINVAL;
		goto out;
	}
	switch (h->cmd) {
	case RCM_CMD_CREATE_ID:
		NEED(struct rcm_create_id);
		ret = cmd_create_id(c, buf);
		break;
	case RCM_CMD_DESTROY_ID:
		NEED(struct rcm_destroy_id);
		ret = cmd_destroy_id(buf);
		break;
	case RCM_CMD_BIND_IP: {
		const struct rcm_bind_ip *b = buf;
		struct sockaddr_storage a;
		struct rcm_id *id;

		NEED(struct rcm_bind_ip);
		memset(&a, 0, sizeof(a));
		memcpy(&a, &b->addr, sizeof(b->addr));
		ret = (id = id_get(b->id)) ? bind_addr(id, &a) : -EINVAL;
		break;
	}
	case RCM_CMD_BIND: {
		const struct rcm_bind *b = buf;
		struct sockaddr_storage a;
		struct rcm_id *id;

		NEED(struct rcm_bind);
		memset(&a, 0, sizeof(a));
		memcpy(&a, &b->addr, b->addr_size <= sizeof(a) ? b->addr_size : sizeof(a));
		ret = (id = id_get(b->id)) ? bind_addr(id, &a) : -EINVAL;
		break;
	}
	case RCM_CMD_RESOLVE_IP: {
		const struct rcm_resolve_ip *r = buf;
		struct sockaddr_storage s, d;
		struct rcm_id *id;

		NEED(struct rcm_resolve_ip);
		memset(&s, 0, sizeof(s));
		memset(&d, 0, sizeof(d));
		memcpy(&s, &r->src_addr, sizeof(r->src_addr));
		memcpy(&d, &r->dst_addr, sizeof(r->dst_addr));
		ret = (id = id_get(r->id)) ? resolve(id, &s, &d, r->timeout_ms) : -EINVAL;
		break;
	}
	case RCM_CMD_RESOLVE_ADDR: {
		const struct rcm_resolve_addr *r = buf;
		struct sockaddr_storage s, d;
		struct rcm_id *id;

		NEED(struct rcm_resolve_addr);
		memset(&s, 0, sizeof(s));
		memset(&d, 0, sizeof(d));
		memcpy(&s, &r->src_addr, r->src_size <= sizeof(s) ? r->src_size : sizeof(s));
		memcpy(&d, &r->dst_addr, r->dst_size <= sizeof(d) ? r->dst_size : sizeof(d));
		ret = (id = id_get(r->id)) ? resolve(id, &s, &d, r->timeout_ms) : -EINVAL;
		break;
	}
	case RCM_CMD_RESOLVE_ROUTE:
		NEED(struct rcm_resolve_route);
		ret = cmd_resolve_route(buf);
		break;
	case RCM_CMD_QUERY_ROUTE:
		NEED(struct rcm_query);
		ret = cmd_query_route(buf);
		break;
	case RCM_CMD_QUERY: {
		const struct rcm_query *q = buf;

		NEED(struct rcm_query);
		if (q->option == RCM_QUERY_ADDR) {
			ret = cmd_query_addr(q);
		} else if (q->option == RCM_QUERY_PATH) {
			struct rcm_query_path_resp r = { 0, 0 };

			reply(q->response, q->out, &r, sizeof(r));
			ret = 0;
		} else {
			ret = -ENOSYS;
		}
		break;
	}
	case RCM_CMD_CONNECT:
		NEED(struct rcm_connect);
		ret = cmd_connect(buf);
		break;
	case RCM_CMD_LISTEN:
		NEED(struct rcm_listen);
		ret = cmd_listen(buf);
		break;
	case RCM_CMD_ACCEPT:
		NEED(struct rcm_accept);
		ret = cmd_accept(buf);
		break;
	case RCM_CMD_REJECT:
		NEED(struct rcm_reject);
		ret = cmd_reject(buf);
		break;
	case RCM_CMD_DISCONNECT:
		NEED(struct rcm_disconnect);
		ret = cmd_disconnect(buf);
		break;
	case RCM_CMD_INIT_QP_ATTR:
		NEED(struct rcm_init_qp_attr);
		ret = cmd_init_qp_attr(buf);
		break;
	case RCM_CMD_GET_EVENT:
		NEED(struct rcm_get_event);
		ret = cmd_get_event(c, buf);
		break;
	case RCM_CMD_SET_OPTION:
		NEED(struct rcm_set_option);
		ret = cmd_set_option(buf);
		break;
	case RCM_CMD_NOTIFY:
		NEED(struct rcm_notify);
		ret = id_get(((const struct rcm_notify *)buf)->id) ? 0 : -EINVAL;
		break;
	case RCM_CMD_JOIN_IP_MCAST: {
		const struct rcm_join_ip_mcast *j = buf;
		struct sockaddr_storage a;
		struct rcm_id *id;

		NEED(struct rcm_join_ip_mcast);
		memset(&a, 0, sizeof(a));
		memcpy(&a, &j->addr, sizeof(j->addr));
		ret = (id = id_get(j->id)) ? join(id, j->uid, &a, j->response, j->out) : -EINVAL;
		break;
	}
	case RCM_CMD_JOIN_MCAST: {
		const struct rcm_join_mcast *j = buf;
		struct sockaddr_storage a;
		struct rcm_id *id;

		NEED(struct rcm_join_mcast);
		memset(&a, 0, sizeof(a));
		memcpy(&a, &j->addr, j->addr_size <= sizeof(a) ? j->addr_size : sizeof(a));
		ret = (id = id_get(j->id)) ? join(id, j->uid, &a, j->response, j->out) : -EINVAL;
		break;
	}
	case RCM_CMD_LEAVE_MCAST:
		NEED(struct rcm_destroy_id);
		ret = cmd_leave(buf);
		break;
	case RCM_CMD_MIGRATE_ID:
		NEED(struct rcm_migrate_id);
		ret = cmd_migrate(c, buf);
		break;
	default:
		ret = -ENOSYS;	/* GET_OPTION, RESOLVE_IB_SERVICE, WRITE_CM_EVENT: not served */
		break;
	}
out:
	if (!--c->inflight && c->closing)
		chan_release(c);	/* the process closed it meanwhile: it ends with its last command */
	pthread_mutex_unlock(&g_lock);
	if (ret) {
		errno = -ret;
		return -1;
	}
	return (ssize_t)len;
}
