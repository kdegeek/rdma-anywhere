// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * ucdev_sim.c - a simulated device with unreliable connected queue pairs (rdmany/ucdev.h): two processes on one
 * machine, the devices and their queue pairs in shared files, with the rules of Apple's Thunderbolt RDMA device as
 * switches, so that the frame link over such a device (tblink_uc.c) runs in the engine's suites with no device.
 *
 *   RDMANY_SIM=<directory>:<port>[,<port>...]   the devices this process holds: "ucsim<port>", LID <port>
 *   RDMANY_SIM_GROUP=a,b[,c,d...]               the cables: a with b, c with d (default 24,28)
 *
 * A device is a file <directory>/uc-<port>.dev: a table of UCS_QPS queue pair slots, all processes together (Apple's
 * device has 11). A queue pair is slot i of its device, number UCS_QPN0 + i: numbers are small, regular and used again
 * by the next queue pair made in the slot, as on the real device. Its receive side is a ring of frames in a file
 * <directory>/uc-<port>-q<i>, which the sender at the other end of the cable maps at its connect and writes into.
 *
 * The rules, each a switch (default: as Apple's device):
 *   RDMANY_UCSIM_HWFC=0      a message that finds no receive posted is dropped, the send completed all the same (an
 *                             InfiniBand unreliable connection); default 1: the send waits in the sender's queue
 *                             until a receive is posted, and completes then (UCDEV_CAP_HWFC)
 *   RDMANY_UCSIM_FRAMES=0    a receive takes a message of fewer frames than it was posted with; default 1: it fails
 *                             and the queue pair is unusable (UCDEV_CAP_FRAMES)
 *   RDMANY_UCSIM_RXMAX=N     frames a queue pair's posted receives may hold together (default 1023): one more is
 *                             refused with ENOMEM
 *   RDMANY_UCSIM_REGFIRST=1  a queue pair uses only the regions registered before it was given its peer
 *                             (UCDEV_CAP_REG_FIRST, as Apple's device): a send from a region registered while a
 *                             queue pair of the device was connected fails and ends the queue pair. Default 0, so
 *                             that the suites run the link's sends from caller memory at all
 *   RDMANY_UCSIM_BATCH=0     the device takes one request a call (the link then hands a burst over frame by frame and
 *                             posts each receive again by itself); default 1: several at once, as the real one
 *   RDMANY_UCSIM_LID=<n>     every device says this LID (default: its port's number). With the queue pair
 *                             numbers, which start at the same value on every device, the two ends of a cable
 *                             then show the same LID and the same numbers, as two Macs would (each has a first
 *                             port and a first queue pair): the device finds its peer by its cable, as Apple's
 *                             kernel finds it through the interface, and whoever tells ends apart by LID or
 *                             number is caught
 *   RDMANY_UCSIM_GRH=0       a queue pair takes its peer by LID and number alone; default 1: only by an address
 *                             (UCDEV_CAP_GRH), EINVAL otherwise, as Apple's device on macOS 26.4
 *   RDMANY_UCSIM_IFDOWN=a[,b]  the IP interface of these devices is down: the device is listed and active, it
 *                             has no address but its table's first entry (`addrs` 0), and a connect from it or
 *                             toward it fails with ETIMEDOUT after RDMANY_UCSIM_RESOLVE_MS (default 50; a second
 *                             on the real device), as does any connect toward an address its peer does not hold
 *                             (the table's first entry among them)
 * and those that are fixed: a message is at most one frame here (the link sends no other); a region is at most
 * UCS_MR_SIZE bytes and a device has UCS_MRS of them in a process; a post names registered memory or is refused
 * (EFAULT), so a link that posts what it did not register fails in the suites.
 *
 * A completed send means the message is in the peer's ring, not that the peer took it. A receive completes when the
 * owner polls: the copy into the posted memory is made then (the controller's own write, on the real device).
 * Nothing is ever delivered into a queue pair that has not been given its peer (qp_connect), and what was sent to a
 * slot's previous queue pair is not seen by the next one.
 *
 * Where this differs from Apple's device as measured (uc_probe anysrc2, owngid, 2026-12-01), on the side of more
 * exposure: here a message goes to the queue pair whose number its sender was given, so any queue pair of the far
 * port can be sent into; Apple's device delivers a frame to the queue pair that was given the SENDER's number, and
 * lets one queue pair only of a port be given a number. An honest pair, each given the other's number, behaves alike
 * on both. Like Apple's, this device resolves an end's own interface address by itself (qp_connect).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "rdmany/ucdev.h"

#define UCS_MAGIC       0x53435555u     /* "UUCS" */
#define UCS_QPS         11
#define UCS_QPN0        0x900u
#define UCS_RING        1024u           /* frames of a queue pair's receive ring */
#define UCS_MRS         100
#define UCS_MR_SIZE     16384000ull
#define UCS_HDR         4096u
#define UCS_PENDING     4096u           /* sends a queue pair may hold (the device's 4,095 requests) */

struct ucs_devfile {
	_Atomic uint32_t magic;
	uint32_t pad;
	struct {
		_Atomic uint32_t pid;   /* 0: free */
		_Atomic uint32_t inc;   /* counts the queue pairs made in this slot */
	} qp[UCS_QPS];
};

struct ucs_ring {
	_Atomic uint32_t magic;
	_Atomic uint32_t inc;           /* the queue pair this ring serves now (the slot's count) */
	_Atomic uint32_t rtr;           /* its owner gave it its peer: messages may land */
	uint32_t pad;
	_Atomic uint64_t prod;          /* messages written by the sender */
	_Atomic uint64_t posted;        /* receives posted by the owner */
	_Atomic uint64_t cons;          /* messages the owner took */
	uint32_t len[UCS_RING];
};

_Static_assert(sizeof(struct ucs_ring) <= 2 * UCS_HDR, "ring header");
#define UCS_RING_HDR    (2 * UCS_HDR)

struct ucdev {
	char dir[200];
	uint32_t port, peer;
	int grh, ifup, peer_ifup;
	unsigned resolve_ms;
	struct ucs_devfile *file;
	struct { uint8_t *va; size_t len; uint32_t key; int late; } mr[UCS_MRS];
	uint32_t next_key;
	int hwfc, frames, regfirst;
	uint32_t connected;             /* queue pairs of this device, in this process, given their peer */
	uint32_t rxmax;
};

struct ucs_post {
	uint64_t id;
	uint8_t *va;
	uint32_t len;
};

struct ucqp {
	struct ucdev *d;
	uint32_t idx, inc;
	struct ucs_ring *rx;            /* this queue pair's own */
	struct ucs_ring *tx;            /* the peer's, mapped at connect */
	uint32_t tx_inc;                /* the peer queue pair it was given (its ring's count then) */
	int broken, fault;
	uint64_t fault_id;
	/* receives posted, in order; sends not yet in the peer's ring, in order; sends done and not yet polled */
	struct ucs_post *rq;
	uint64_t rq_head, rq_tail;
	struct ucs_post *sq;
	uint64_t sq_head, sq_tail;
	uint64_t *done;
	uint64_t done_head, done_tail;
	uint32_t rx_depth, tx_depth;
};

static size_t ring_bytes(void)
{
	return UCS_RING_HDR + (size_t)UCS_RING * UCDEV_FRAME;
}

static uint8_t *ring_slot(struct ucs_ring *r, uint64_t n)
{
	return (uint8_t *)r + UCS_RING_HDR + (size_t)(n % UCS_RING) * UCDEV_FRAME;
}

static const char *sim_env(char *dir, size_t dirlen)
{
	const char *v = getenv("RDMANY_SIM"), *colon;
	size_t n;

	if (!v || !*v)
		return NULL;
	colon = strrchr(v, ':');
	n = colon ? (size_t)(colon - v) : strlen(v);
	if (n >= dirlen)
		n = dirlen - 1;
	memcpy(dir, v, n);
	dir[n] = 0;
	return colon ? colon + 1 : "";
}

/* The other end of the cable of `port` and the cable's number; -1 if none (link_sim.c's rule). */
static int cable_num(uint32_t port, uint32_t *peer, uint32_t *cable)
{
	const char *g = getenv("RDMANY_SIM_GROUP");
	long v[16];
	int n = 0;

	if (!g || !*g)
		g = "24,28";
	while (*g && n < 16) {
		char *end;

		v[n] = strtol(g, &end, 0);
		if (end == g)
			break;
		n++;
		g = *end == ',' ? end + 1 : end;
	}
	for (int i = 0; i < n; i++) {
		if ((uint32_t)v[i] != port)
			continue;
		if ((i ^ 1) >= n)
			return -1;
		*peer = (uint32_t)v[i ^ 1];
		*cable = (uint32_t)i / 2;
		return 0;
	}
	return -1;
}

static int cable_of(uint32_t port, uint32_t *peer)
{
	uint32_t cable;

	return cable_num(port, peer, &cable);
}

int ucdev_sim_cable(uint32_t port, uint32_t *peer, uint32_t *cable, char *dir, size_t dirlen)
{
	if (!sim_env(dir, dirlen) || cable_num(port, peer, cable) || *peer == port)
		return -ENODEV;
	return 0;
}

int ucdev_sim_ports(uint32_t *ports, int max)
{
	char dir[200];
	const char *v = sim_env(dir, sizeof(dir));
	int n = 0;

	while (v && *v && n < max) {
		char *end;
		long p = strtol(v, &end, 0);

		if (end == v)
			break;
		ports[n++] = (uint32_t)p;
		v = *end == ',' ? end + 1 : end;
	}
	return n;
}

static void *map_file(const char *path, size_t len)
{
	/* a plain file of the simulation's folder, never one reached through a link */
	int fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	struct stat st;
	void *p;

	if (fd < 0)
		return NULL;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1) {
		close(fd);
		return NULL;
	}
	flock(fd, LOCK_EX);
	if (ftruncate(fd, (off_t)len)) {
		close(fd);
		return NULL;
	}
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	flock(fd, LOCK_UN);
	close(fd);
	return p == MAP_FAILED ? NULL : p;
}

static int pid_alive(uint32_t pid)
{
	char path[64], state = 0;
	FILE *f;

	if (!pid)
		return 0;
	if (kill((pid_t)pid, 0) && errno != EPERM)
		return 0;
	/* a process that exited and was not reaped yet is gone too */
	snprintf(path, sizeof(path), "/proc/%u/stat", pid);
	f = fopen(path, "r");
	if (f) {
		if (fscanf(f, "%*d (%*[^)]) %c", &state) != 1)
			state = 0;
		fclose(f);
	}
	return state != 'Z' && state != 'X';
}

static int env_on(const char *name)
{
	const char *v = getenv(name);

	return !(v && *v && !atoi(v));
}

/* Is the IP interface of the device of `port` up (RDMANY_UCSIM_IFDOWN does not name it)? */
static int if_up(uint32_t port)
{
	const char *v = getenv("RDMANY_UCSIM_IFDOWN");

	while (v && *v) {
		char *end;
		unsigned long p = strtoul(v, &end, 0);

		if (end == v)
			break;
		if (p == port)
			return 0;
		v = *end == ',' ? end + 1 : end;
	}
	return 1;
}

/* A device's addresses: the table's first entry (the form of its hardware address, there in any case), and the
 * address of its IP interface, which it has only while that interface is up. Both link-local. */
static void gid_default(uint32_t port, uint8_t g[16])
{
	memset(g, 0, 16);
	g[0] = 0xfe;
	g[1] = 0x80;
	g[11] = 0xff;
	g[12] = 0xfe;
	g[14] = (uint8_t)(port >> 8);
	g[15] = (uint8_t)port;
}

static void gid_addr(uint32_t port, uint8_t g[16])
{
	memset(g, 0, 16);
	g[0] = 0xfe;
	g[1] = 0x80;
	g[13] = 1;
	g[14] = (uint8_t)(port >> 8);
	g[15] = (uint8_t)port;
}

/* The LID a device of `port` says: its port's number, or the one every device is told to say. */
static uint32_t lid_of(uint32_t port)
{
	const char *v = getenv("RDMANY_UCSIM_LID");

	return v && *v ? (uint32_t)strtoul(v, NULL, 0) : port;
}

static void fill_info(uint32_t port, struct ucdev_info *out)
{
	const char *v;
	uint32_t peer;

	memset(out, 0, sizeof(*out));
	snprintf(out->name, sizeof(out->name), "ucsim%u", port);
	out->active = !cable_of(port, &peer) && peer != port;
	out->lid = lid_of(port);
	gid_default(port, out->gid);
	out->addrs = if_up(port) ? 1 : 0;
	out->caps = (env_on("RDMANY_UCSIM_HWFC") ? UCDEV_CAP_HWFC : 0) | (env_on("RDMANY_UCSIM_FRAMES") ? UCDEV_CAP_FRAMES : 0) |
		    (env_on("RDMANY_UCSIM_GRH") ? UCDEV_CAP_GRH : 0) |
		    ((v = getenv("RDMANY_UCSIM_REGFIRST")) && *v && atoi(v) ? UCDEV_CAP_REG_FIRST : 0);
	out->max_qp = UCS_QPS;
	out->max_mr = UCS_MRS;
	out->max_mr_size = UCS_MR_SIZE;
	out->max_wr = UCS_PENDING - 1;
	out->max_rx_frames = (v = getenv("RDMANY_UCSIM_RXMAX")) && *v ? (uint32_t)strtoul(v, NULL, 0) : 1023;
}

static int ucs_list(struct ucdev_info *out, int max)
{
	char dir[200];
	const char *ports = sim_env(dir, sizeof(dir));
	int n = 0;

	while (ports && *ports) {
		char *end;
		long p = strtol(ports, &end, 0);

		if (end == ports)
			break;
		if (n < max)
			fill_info((uint32_t)p, &out[n]);
		n++;
		ports = *end == ',' ? end + 1 : end;
	}
	return n;
}

static void ucs_close(struct ucdev *d)
{
	if (!d)
		return;
	if (d->file)
		munmap(d->file, UCS_HDR);
	free(d);
}

static int ucs_open(const char *name, struct ucdev **out)
{
	struct ucdev_info info;
	struct ucdev *d;
	char path[256];
	const char *v;
	unsigned port = 0;

	if (sscanf(name, "ucsim%u", &port) != 1)
		return -ENODEV;
	d = calloc(1, sizeof(*d));
	if (!d)
		return -ENOMEM;
	if (!sim_env(d->dir, sizeof(d->dir)) || cable_of(port, &d->peer) || d->peer == port) {
		fprintf(stderr, "rdmany: simulated device %s: port %u has no cable in RDMANY_SIM_GROUP\n", name, port);
		free(d);
		return -ENODEV;
	}
	d->port = port;
	fill_info(port, &info);
	d->hwfc = !!(info.caps & UCDEV_CAP_HWFC);
	d->frames = !!(info.caps & UCDEV_CAP_FRAMES);
	d->grh = !!(info.caps & UCDEV_CAP_GRH);
	d->regfirst = !!(info.caps & UCDEV_CAP_REG_FIRST);
	d->ifup = if_up(port);
	d->peer_ifup = if_up(d->peer);
	d->resolve_ms = (v = getenv("RDMANY_UCSIM_RESOLVE_MS")) && *v ? (unsigned)strtoul(v, NULL, 0) : 50;
	d->rxmax = info.max_rx_frames;
	d->next_key = 1;
	mkdir(d->dir, 0700);
	snprintf(path, sizeof(path), "%s/uc-%u.dev", d->dir, port);
	d->file = map_file(path, UCS_HDR);
	if (!d->file) {
		int err = errno;

		free(d);
		return -(err ? err : EIO);
	}
	atomic_store(&d->file->magic, UCS_MAGIC);
	*out = d;
	return 0;
}

static int ucs_info(struct ucdev *d, struct ucdev_info *out)
{
	fill_info(d->port, out);
	return 0;
}

static int ucs_reg(struct ucdev *d, void *va, size_t len, uint32_t *key, void **mr)
{
	if (!len || len > UCS_MR_SIZE)
		return -EINVAL;
	for (int i = 0; i < UCS_MRS; i++) {
		if (d->mr[i].len)
			continue;
		d->mr[i].va = va;
		d->mr[i].len = len;
		d->mr[i].late = d->connected != 0;
		d->mr[i].key = d->next_key++;
		*key = d->mr[i].key;
		*mr = &d->mr[i];
		return 0;
	}
	return -ENOMEM;
}

static int ucs_dereg(struct ucdev *d, void *mr)
{
	for (int i = 0; i < UCS_MRS; i++)
		if (mr == &d->mr[i] && d->mr[i].len) {
			d->mr[i].len = 0;
			return 0;
		}
	return -ENOENT;
}

/* 1: registered memory; 2: registered, but after a queue pair was connected, on a device that maps a region for a
 * queue pair only when the queue pair starts; 0: not registered. */
static int mr_ok(struct ucdev *d, const uint8_t *va, uint32_t len, uint32_t key)
{
	for (int i = 0; i < UCS_MRS; i++)
		if (d->mr[i].len && d->mr[i].key == key && va >= d->mr[i].va && len <= d->mr[i].len &&
		    (size_t)(va - d->mr[i].va) <= d->mr[i].len - len)
			return d->regfirst && d->mr[i].late ? 2 : 1;
	return 0;
}

static void ucs_qp_destroy(struct ucqp *q)
{
	if (!q)
		return;
	if (q->rx) {
		atomic_store(&q->rx->rtr, 0);
		munmap(q->rx, ring_bytes());
	}
	if (q->tx) {
		munmap(q->tx, ring_bytes());
		if (q->d && q->d->connected)
			q->d->connected--;
	}
	if (q->d && q->d->file && atomic_load(&q->d->file->qp[q->idx].pid) == (uint32_t)getpid() &&
	    atomic_load(&q->d->file->qp[q->idx].inc) == q->inc)
		atomic_store(&q->d->file->qp[q->idx].pid, 0);
	free(q->rq);
	free(q->sq);
	free(q->done);
	free(q);
}

/* the tests' switch: no queue pair from the device of g_refuse_port for the next g_refuse asks */
static uint32_t g_refuse_port;
static atomic_int g_refuse;

void ucdev_sim_refuse_qp(uint32_t port, int n)
{
	g_refuse_port = port;
	atomic_store(&g_refuse, n);
}

static int ucs_qp_create(struct ucdev *d, uint32_t tx_depth, uint32_t rx_depth, struct ucqp **out, struct ucdev_addr *mine)
{
	struct ucqp *q;
	char path[256];
	int idx = -1, fd;

	if (tx_depth >= UCS_PENDING || rx_depth >= UCS_PENDING)
		return -EINVAL;
	if (d->port == g_refuse_port && atomic_load(&g_refuse) > 0) {
		atomic_fetch_sub(&g_refuse, 1);
		return -ENOMEM;
	}
	q = calloc(1, sizeof(*q));
	if (!q)
		return -ENOMEM;
	q->d = d;
	q->tx_depth = tx_depth;
	q->rx_depth = rx_depth;
	q->rq = calloc(UCS_PENDING, sizeof(*q->rq));
	q->sq = calloc(UCS_PENDING, sizeof(*q->sq));
	q->done = calloc(UCS_PENDING, sizeof(*q->done));
	if (!q->rq || !q->sq || !q->done) {
		ucs_qp_destroy(q);
		return -ENOMEM;
	}
	/* a slot of the device, taken under the device file's lock: free, or left by a process that is gone */
	snprintf(path, sizeof(path), "%s/uc-%u.dev", d->dir, d->port);
	fd = open(path, O_RDWR);
	if (fd >= 0)
		flock(fd, LOCK_EX);
	for (int i = 0; i < UCS_QPS && idx < 0; i++) {
		uint32_t pid = atomic_load(&d->file->qp[i].pid);

		if (!pid || !pid_alive(pid))
			idx = i;
	}
	if (idx >= 0) {
		q->idx = (uint32_t)idx;
		q->inc = atomic_load(&d->file->qp[idx].inc) + 1;
		atomic_store(&d->file->qp[idx].inc, q->inc);
		atomic_store(&d->file->qp[idx].pid, (uint32_t)getpid());
	}
	if (fd >= 0) {
		flock(fd, LOCK_UN);
		close(fd);
	}
	if (idx < 0) {
		q->d = NULL;
		ucs_qp_destroy(q);
		return -ENOMEM;         /* the device has no queue pair left */
	}
	snprintf(path, sizeof(path), "%s/uc-%u-q%d", d->dir, d->port, idx);
	q->rx = map_file(path, ring_bytes());
	if (!q->rx) {
		ucs_qp_destroy(q);
		return -EIO;
	}
	/* a new queue pair in the slot: nothing of the previous one's is seen */
	atomic_store(&q->rx->rtr, 0);
	atomic_store(&q->rx->inc, q->inc);
	atomic_store(&q->rx->cons, atomic_load(&q->rx->prod));
	atomic_store(&q->rx->posted, atomic_load(&q->rx->prod));
	atomic_store(&q->rx->magic, UCS_MAGIC);
	memset(mine, 0, sizeof(*mine));
	mine->qpn = UCS_QPN0 + (uint32_t)idx;
	mine->lid = lid_of(d->port);
	if (d->grh) {
		/* the interface's address first, while it has one; the table's first entry last */
		if (d->ifup)
			gid_addr(d->port, mine->gid[mine->ngid++]);
		gid_default(d->port, mine->gid[mine->ngid++]);
	}
	*out = q;
	return 0;
}

static int ucs_qp_connect(struct ucqp *q, const struct ucdev_addr *peer)
{
	char path[256];

	if (q->tx)
		return -EISCONN;
	/* the peer is the far end of this device's cable, whatever LID the ends say (lid_of) */
	if (peer->lid != lid_of(q->d->peer) || peer->qpn < UCS_QPN0 || peer->qpn >= UCS_QPN0 + UCS_QPS)
		return -EINVAL;
	if (q->d->grh) {
		uint8_t want[16];
		int found = 0;

		uint8_t own[16];
		int found_own = 0;

		if (!peer->ngid)
			return -EINVAL;         /* by LID and number alone: refused at once */
		/* the device resolves the address through its IP interface: the peer's interface address answers when
		 * both interfaces are up; this end's own interface address resolves by itself while its interface is up
		 * (as measured on Apple's device: the address is a formality on a cable with two ends, uc_probe owngid) */
		gid_addr(q->d->peer, want);
		gid_addr(q->d->port, own);
		for (uint32_t i = 0; i < peer->ngid && i < UCDEV_GIDS; i++) {
			found |= !memcmp(peer->gid[i], want, 16);
			found_own |= !memcmp(peer->gid[i], own, 16);
		}
		if (!q->d->ifup || !((found && q->d->peer_ifup) || found_own)) {
			usleep(q->d->resolve_ms * 1000u);
			return -ETIMEDOUT;
		}
	}
	snprintf(path, sizeof(path), "%s/uc-%u-q%u", q->d->dir, q->d->peer, peer->qpn - UCS_QPN0);
	q->tx = map_file(path, ring_bytes());
	if (!q->tx)
		return -EIO;
	q->tx_inc = atomic_load(&q->tx->inc);
	atomic_store(&q->rx->rtr, 1);
	q->d->connected++;
	return 0;
}

/* Put the sends that can go now into the peer's ring, in order. */
static void ucs_flush(struct ucqp *q)
{
	while (q->tx && q->sq_head != q->sq_tail) {
		struct ucs_post *p = &q->sq[q->sq_head % UCS_PENDING];
		uint64_t prod = atomic_load_explicit(&q->tx->prod, memory_order_relaxed);
		int there = atomic_load(&q->tx->magic) == UCS_MAGIC && atomic_load(&q->tx->inc) == q->tx_inc && atomic_load(&q->tx->rtr);
		int room = there && prod < atomic_load_explicit(&q->tx->posted, memory_order_acquire);

		if (!room) {
			if (q->d->hwfc)
				return;         /* it waits, and so does everything behind it */
			/* dropped on the way, and the device took it all the same */
		} else {
			memcpy(ring_slot(q->tx, prod), p->va, p->len);
			q->tx->len[prod % UCS_RING] = p->len;
			atomic_store_explicit(&q->tx->prod, prod + 1, memory_order_release);
		}
		q->done[q->done_tail++ % UCS_PENDING] = p->id;
		q->sq_head++;
	}
}

static int ucs_post_send(struct ucqp *q, uint64_t id, const void *va, uint32_t len, uint32_t key)
{
	struct ucs_post *p;
	int ok;

	if (q->broken)
		return -EIO;
	if (!len || len > UCDEV_FRAME)
		return -EMSGSIZE;
	if (!(ok = mr_ok(q->d, va, len, key)))
		return -EFAULT;
	if (q->sq_tail - q->sq_head + (q->done_tail - q->done_head) >= q->tx_depth)
		return -EAGAIN;
	if (ok == 2) {
		/* the controller's read of a region it has no mapping for: the request fails and the queue pair ends */
		q->fault_id = id;
		q->fault = 1;
		return 0;
	}
	p = &q->sq[q->sq_tail++ % UCS_PENDING];
	p->id = id;
	p->va = (uint8_t *)(uintptr_t)va;
	p->len = len;
	ucs_flush(q);
	return 0;
}

static int ucs_post_recv(struct ucqp *q, uint64_t id, void *va, uint32_t len, uint32_t key)
{
	struct ucs_post *p;

	if (q->broken)
		return -EIO;
	if (!len || len % UCDEV_FRAME)
		return -EINVAL;
	if (!mr_ok(q->d, va, len, key))
		return -EFAULT;
	if (q->rq_tail - q->rq_head >= q->rx_depth)
		return -EAGAIN;
	if (q->rq_tail - q->rq_head >= q->d->rxmax)
		return -ENOMEM;
	p = &q->rq[q->rq_tail++ % UCS_PENDING];
	p->id = id;
	p->va = va;
	p->len = len;
	atomic_store_explicit(&q->rx->posted, atomic_load_explicit(&q->rx->posted, memory_order_relaxed) + 1, memory_order_release);
	return 0;
}

static int ucs_poll(struct ucqp *q, struct ucdev_wc *wc, int max)
{
	int n = 0;

	if (q->broken)
		return 0;
	if (q->fault) {
		wc[0].id = q->fault_id;
		wc[0].len = 0;
		wc[0].recv = 0;
		wc[0].status = 5;
		q->broken = 1;
		return 1;
	}
	ucs_flush(q);
	while (n < max && q->done_head != q->done_tail) {
		wc[n].id = q->done[q->done_head++ % UCS_PENDING];
		wc[n].len = 0;
		wc[n].recv = 0;
		wc[n].status = 0;
		n++;
	}
	while (n < max && q->rq_head != q->rq_tail) {
		uint64_t cons = atomic_load_explicit(&q->rx->cons, memory_order_relaxed);
		struct ucs_post *p = &q->rq[q->rq_head % UCS_PENDING];
		uint32_t len;

		if (cons == atomic_load_explicit(&q->rx->prod, memory_order_acquire))
			break;
		len = q->rx->len[cons % UCS_RING];
		wc[n].id = p->id;
		wc[n].recv = 1;
		if (len > p->len || len > UCDEV_FRAME) {
			/* the ring says more than the receive, or than a slot, holds (a file written by something that is
			 * not this device): nothing is copied, the receive fails and the ring with it */
			wc[n].len = 0;
			wc[n].status = 1;
			q->broken = 1;
			return n + 1;
		}
		if (q->d->frames && p->len != UCDEV_FRAME) {
			/* a message of one frame in a receive of several: the device fails it and the ring with it */
			wc[n].len = 0;
			wc[n].status = 1;
			q->broken = 1;
			return n + 1;
		}
		memcpy(p->va, ring_slot(q->rx, cons), len);
		wc[n].len = len;
		wc[n].status = 0;
		atomic_store_explicit(&q->rx->cons, cons + 1, memory_order_release);
		q->rq_head++;
		n++;
	}
	return n;
}

/* Several at once, as the real device takes them: all or none. */
static int ucs_post_sendv(struct ucqp *q, uint64_t id0, const void *va, uint32_t n, uint32_t last_len, uint32_t key)
{
	if (!n || n > UCDEV_BATCH)
		return -EINVAL;
	if (q->sq_tail - q->sq_head + (q->done_tail - q->done_head) + n > q->tx_depth)
		return -EAGAIN;
	for (uint32_t i = 0; i < n; i++) {
		int rc = ucs_post_send(q, id0 + i, (const uint8_t *)va + (size_t)i * UCDEV_FRAME, i + 1 == n ? last_len : UCDEV_FRAME, key);

		if (rc)
			return rc == -EAGAIN ? -EIO : rc;       /* room was counted: a part of a batch cannot be left */
	}
	return 0;
}

static int ucs_post_recvv(struct ucqp *q, uint64_t id0, void *const va[], uint32_t n, uint32_t key)
{
	if (!n || n > UCDEV_BATCH)
		return -EINVAL;
	if (q->rq_tail - q->rq_head + n > q->rx_depth)
		return -EAGAIN;
	if (q->rq_tail - q->rq_head + n > q->d->rxmax)
		return -ENOMEM;
	for (uint32_t i = 0; i < n; i++) {
		int rc = ucs_post_recv(q, id0 + i, va[i], UCDEV_FRAME, key);

		if (rc)
			return rc == -EAGAIN ? -EIO : rc;
	}
	return 0;
}

/* The calls that make or unmake something in the device, counted and, where asked, written down with their times:
 * what the link's gate is to keep apart between processes (tblink_uc.c, tbu_gate_take).
 *   RDMANY_UCSIM_OPLOG=<file>  each such call appends "E <process> <call> <ns>" when it begins and "L ..." when it
 *                               ends (one write each, so the lines of several processes do not mix)
 *   RDMANY_UCSIM_OP_MS=<ms>    each such call lasts at least this long */
static _Atomic unsigned long ucs_g_calls;

unsigned long ucdev_sim_calls(void)
{
	return atomic_load(&ucs_g_calls);
}

static void ucs_trace(const char *call, int leave)
{
	const char *path = getenv("RDMANY_UCSIM_OPLOG"), *ms = getenv("RDMANY_UCSIM_OP_MS");
	struct timespec ts;
	char line[96];
	int fd, n;

	if (!leave) {
		atomic_fetch_add(&ucs_g_calls, 1);
		if (!path && !(ms && *ms))
			return;
	} else if (ms && *ms) {
		usleep((useconds_t)strtoul(ms, NULL, 0) * 1000u);
	}
	if (!path || !*path)
		return;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	n = snprintf(line, sizeof(line), "%c %ld %s %llu\n", leave ? 'L' : 'E', (long)getpid(), call,
		     (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600)) >= 0) {
		if (write(fd, line, (size_t)n) != n) {
			/* a line less in a test's log */
		}
		close(fd);
	}
}

static int ucs_open_t(const char *name, struct ucdev **out)
{
	int rc;

	ucs_trace("open", 0);
	rc = ucs_open(name, out);
	ucs_trace("open", 1);
	return rc;
}

static void ucs_close_t(struct ucdev *d)
{
	ucs_trace("close", 0);
	ucs_close(d);
	ucs_trace("close", 1);
}

static int ucs_qp_create_t(struct ucdev *d, uint32_t tx_depth, uint32_t rx_depth, struct ucqp **out, struct ucdev_addr *mine)
{
	int rc;

	ucs_trace("qp_create", 0);
	rc = ucs_qp_create(d, tx_depth, rx_depth, out, mine);
	ucs_trace("qp_create", 1);
	return rc;
}

static void ucs_qp_destroy_t(struct ucqp *q)
{
	ucs_trace("qp_destroy", 0);
	ucs_qp_destroy(q);
	ucs_trace("qp_destroy", 1);
}

const struct ucdev_ops ucdev_sim = {
	.name = "ucsim",
	.list = ucs_list,
	.open = ucs_open_t,
	.close = ucs_close_t,
	.info = ucs_info,
	.reg = ucs_reg,
	.dereg = ucs_dereg,
	.qp_create = ucs_qp_create_t,
	.qp_connect = ucs_qp_connect,
	.qp_destroy = ucs_qp_destroy_t,
	.post_send = ucs_post_send,
	.post_recv = ucs_post_recv,
	.poll = ucs_poll,
	.post_sendv = ucs_post_sendv,
	.post_recvv = ucs_post_recvv,
};

/* The same device without the calls that take several requests at once (RDMANY_UCSIM_BATCH=0): the link's other
 * path. */
const struct ucdev_ops ucdev_sim_single = {
	.name = "ucsim",
	.list = ucs_list,
	.open = ucs_open_t,
	.close = ucs_close_t,
	.info = ucs_info,
	.reg = ucs_reg,
	.dereg = ucs_dereg,
	.qp_create = ucs_qp_create_t,
	.qp_connect = ucs_qp_connect,
	.qp_destroy = ucs_qp_destroy_t,
	.post_send = ucs_post_send,
	.post_recv = ucs_post_recv,
	.poll = ucs_poll,
};
