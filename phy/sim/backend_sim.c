// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * backend_sim.c - simulation backend: several processes on one machine.
 *
 *   RDMANY_SIM=<directory>:<port>[,<port>...]   the simulated cable's directory
 *       (use a tmpfs such as /dev/shm) and the ends (ports) this process owns;
 *   RDMANY_SIM_GROUP=1,2        the ends of the cable (read by the process that
 *       creates the directory's table; default 1,2);
 *   RDMANY_SIM_WINDOW_LOG2=25   window size;
 *   RDMANY_SIM_MODEL=wc|none    wc (default): write-combining stores reach
 *       the peer only at a fence, in a random order (the engine's design notes,
 *       section 8); none: plain shared memory;
 *   RDMANY_SIM_CAPS=nodirect|nochoose|mac1|mac2   host model, for every port,
 *       or per port as "1:mac1,2:nodirect" (ports not named: the default):
 *         nodirect  no mapping of caller memory;
 *         nochoose  the system chooses bus addresses, each area aligned (bounce only);
 *         mac1      macOS with driver ABI 1: one DMA buffer per endpoint, at most
 *                   64 MiB, placed by the system off any large alignment; the
 *                   areas are cut from it (rdmany/rxpool.h);
 *         mac2      macOS with driver ABI 2: one DMA buffer per area, aligned by
 *                   the driver, placed by the system;
 *       mac1 and mac2 also use 16 KiB DMA pages and no caller-memory mapping;
 *   RDMANY_SIM_WIRE=<fixed_ns>:<bytes_per_second>   deliver stores through a
 *       wire thread after a fixed delay and at a byte rate;
 *   RDMANY_SIM_SEED=<n>         seed of the eviction order;
 *   RDMANY_SIM_DROP_FENCE=1     fences do nothing: what a transport that
 *       forgot its fence would see (the tests expect corruption).
 *
 * A DMA buffer is a sparse file named by its bus address, listed in the
 * fabric's table so that a peer finds the buffer that holds a registered area.
 * A peer's window maps that file from the registered address, file-backed up
 * to the registered size only: past it the window is inaccessible, so a sender
 * that overruns an area faults instead of writing into the next one. The
 * control page is emulated over a table in the file "fabric", with the
 * register layout of rdmany/ctlpage.h: a window is "installed" when the peer
 * is present and has registered its area.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "rdmany/backend.h"
#include "rdmany/ctlpage.h"
#include "rdmany/rxpool.h"

#define SIM_MAGIC      0x4D49535Au   /* "ZSIM": layout with the buffer table, 24 ports */
#define SIM_MAX_PORTS  24            /* ports of a fabric: up to 23 peer slots each */
#define SIM_MAX_BUFS   64            /* DMA buffers listed per port */
#define SIM_MAC_PAGE   0x4000u
#define SIM_MAC_MAX_BUF 0x4000000u   /* the driver's limit per buffer (64 MiB) */
#define SIM_WC_BUFFERS 12            /* dirty pieces kept before random eviction */
#define SIM_LINE       64u

struct sim_port {
	uint32_t port;
	_Atomic uint32_t present;
	_Atomic uint32_t pid;
	_Atomic uint32_t host_state;
	_Atomic uint32_t events;
	_Atomic uint32_t scratch;
	_Atomic uint64_t rx_addr[SIM_MAX_PORTS];
	_Atomic uint32_t rx_ctrl[SIM_MAX_PORTS];
	_Atomic uint32_t refusal[SIM_MAX_PORTS];
	_Atomic uint64_t buf_bus[SIM_MAX_BUFS];   /* DMA buffers of this port (bus, bytes); len 0 = free */
	_Atomic uint64_t buf_len[SIM_MAX_BUFS];
};

struct sim_table {
	_Atomic uint32_t magic;
	uint32_t window_log2;
	uint32_t nports;
	uint32_t generation;
	struct sim_port ports[SIM_MAX_PORTS];
};

struct sim_area {
	uint64_t bus;
	int fd;
	struct sim_area *next;
};

struct sim_map {
	uint8_t *va;          /* what the caller got */
	uint8_t *shared;      /* the peer's file */
	size_t len;
	int wc;
	struct sim_map *next;
};

struct sim_user {
	void *va;
	size_t len;
	struct sim_user *next;
};

struct sim_piece {
	uint8_t *shadow, *shared;
	uint32_t len;
};

struct wire_item {
	uint64_t due_ns;
	uint8_t *dst;
	uint32_t len;
	uint8_t data[];
};

struct sim_ep {
	struct rdmany_link_ep ep;
	char dir[200];
	struct sim_table *fab;
	unsigned index;           /* my entry in fab->ports */
	uint64_t window;
	struct sim_area *areas;
	struct sim_map *maps;
	struct sim_user *users;
	uint64_t next_bus;
	/* macOS models: areas from system-placed buffers */
	int mac_model;            /* 0, 1 (driver ABI 1) or 2 (ABI 2) */
	struct rdmany_rxpool pool;
	int pool_ready;
	struct { uint8_t *va; size_t len; uint64_t bus; } sbuf[RDMANY_RXPOOL_MAX];
	atomic_flag lock;         /* pieces, wire queue */
	struct sim_piece *pieces;
	unsigned npieces, cap_pieces;
	uint64_t rng;
	/* wire model */
	int drop_fence;
	int wire;
	uint64_t wire_fixed_ns;
	double wire_ns_per_byte;
	pthread_t wire_thread;
	_Atomic int wire_stop;
	struct wire_item **wq;
	_Atomic unsigned wq_head, wq_tail;
	unsigned wq_cap;
	uint64_t wire_last_due;
};

static void lock(struct sim_ep *s)
{
	while (atomic_flag_test_and_set_explicit(&s->lock, memory_order_acquire))
		rdmany_arch_pause();
}

static void unlock(struct sim_ep *s)
{
	atomic_flag_clear_explicit(&s->lock, memory_order_release);
}

/* At exit (backend.h, rdmany_at_exit), tried for about 100 ms and never waited for: 0 had, -1 not (the store is then
 * left out, as at an abnormal end). Elsewhere: lock(). */
static int lock_maybe_exit(struct sim_ep *s)
{
	struct timespec nap = { 0, 1000000 };

	if (!rdmany_at_exit) {
		lock(s);
		return 0;
	}
	for (int i = 0; i < 100; i++) {
		if (!atomic_flag_test_and_set_explicit(&s->lock, memory_order_acquire))
			return 0;
		nanosleep(&nap, NULL);
	}
	return -1;
}

static uint64_t rnd(struct sim_ep *s)
{
	uint64_t x = s->rng;
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return s->rng = x;
}

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static const char *sim_env(char *dir, size_t dirlen)
{
	const char *v = getenv("RDMANY_SIM");
	if (!v || !*v)
		return NULL;
	const char *colon = strrchr(v, ':');
	size_t n = colon ? (size_t)(colon - v) : strlen(v);
	if (n >= dirlen)
		n = dirlen - 1;
	memcpy(dir, v, n);
	dir[n] = 0;
	return colon ? colon + 1 : "";
}

static int sim_enumerate(char specs[][RDMANY_SPEC_MAX], int max)
{
	char dir[200];
	const char *ports = sim_env(dir, sizeof(dir));
	int n = 0;
	while (ports && *ports && n < max) {
		char *end;
		long p = strtol(ports, &end, 0);
		if (end == ports)
			break;
		snprintf(specs[n++], RDMANY_SPEC_MAX, "%ld", p);
		ports = *end == ',' ? end + 1 : end;
	}
	return n;
}

/* A file descriptor could not be had (EMFILE: this process's limit; ENFILE: the system's): one line that names it,
 * with the limit, and the errno for the caller to pass on, never EIO. Any other errno: returned as it is. */
static int sim_fd_short(const char *what, int err)
{
	struct rlimit rl;

	if (err != EMFILE && err != ENFILE)
		return -err;
	if (getrlimit(RLIMIT_NOFILE, &rl))
		rl.rlim_cur = 0;
	if (err == EMFILE)
		fprintf(stderr, "rdmany sim: %s: %s (EMFILE): this process has no file descriptor left (soft limit %llu, ulimit -n); "
			"a simulated device holds one per peer slot, its areas' files\n", what, strerror(err), (unsigned long long)rl.rlim_cur);
	else
		fprintf(stderr, "rdmany sim: %s: %s (ENFILE): the system has no open file left (fs.file-max)\n", what,
			strerror(err));
	return -err;
}

/* The fabric's table; NULL with errno set (a descriptor that could not be had: said, sim_fd_short). */
static struct sim_table *table_open(const char *dir)
{
	char path[256];
	snprintf(path, sizeof(path), "%s/table", dir);
	mkdir(dir, 0700);
	int fd = open(path, O_RDWR | O_CREAT, 0600);
	if (fd < 0) {
		int err = errno;
		sim_fd_short(path, err);
		errno = err;
		return NULL;
	}
	flock(fd, LOCK_EX);
	if (ftruncate(fd, sizeof(struct sim_table))) {
		close(fd);
		return NULL;
	}
	struct sim_table *f = mmap(NULL, sizeof(*f), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (f == MAP_FAILED) {
		close(fd);
		return NULL;
	}
	if (atomic_load(&f->magic) != SIM_MAGIC) {
		const char *g = getenv("RDMANY_SIM_GROUP");
		const char *w = getenv("RDMANY_SIM_WINDOW_LOG2");
		if (!g || !*g)
			g = "1,2";
		f->nports = 0;
		while (*g && f->nports < SIM_MAX_PORTS) {
			char *end;
			long p = strtol(g, &end, 0);
			if (end == g)
				break;
			/* ascending order: the order in which peer slots are numbered */
			unsigned i = f->nports++;
			while (i > 0 && f->ports[i - 1].port > (uint32_t)p) {
				f->ports[i].port = f->ports[i - 1].port;
				i--;
			}
			f->ports[i].port = (uint32_t)p;
			g = *end == ',' ? end + 1 : end;
		}
		if (*g && f->nports == SIM_MAX_PORTS)
			fprintf(stderr, "rdmany sim: RDMANY_SIM_GROUP names more than %d ports: '%s' left out\n",
				SIM_MAX_PORTS, g);
		f->window_log2 = w && *w ? (uint32_t)strtoul(w, NULL, 0) : 25;
		f->generation = (uint32_t)now_ns() | 1;
		atomic_store(&f->magic, SIM_MAGIC);
	}
	flock(fd, LOCK_UN);
	close(fd);
	return f;
}

/* Slot k of the port at index me: the k-th other port. */
static int slot_to_index(const struct sim_table *f, unsigned me, unsigned k)
{
	for (unsigned i = 0; i < f->nports; i++) {
		if (i == me)
			continue;
		if (k-- == 0)
			return (int)i;
	}
	return -1;
}

static unsigned index_to_slot(unsigned me, unsigned other)
{
	return other < me ? other : other - 1;
}

static void bump_events(struct sim_table *f)
{
	for (unsigned i = 0; i < f->nports; i++)
		atomic_fetch_add(&f->ports[i].events, 1);
}

static int port_alive(struct sim_port *p)
{
	uint32_t pid = atomic_load(&p->pid);
	if (!atomic_load(&p->present) || !pid)
		return 0;
	if (kill((pid_t)pid, 0) && errno != EPERM)
		return 0;
	/* a process that exited and was not reaped yet is gone too */
	char path[64], state = 0;
	snprintf(path, sizeof(path), "/proc/%u/stat", pid);
	FILE *f = fopen(path, "r");
	if (f) {
		if (fscanf(f, "%*d (%*[^)]) %c", &state) != 1)
			state = 0;
		fclose(f);
	}
	return state != 'Z' && state != 'X';
}

static void area_path(struct sim_ep *s, char *path, size_t n, uint32_t port, uint64_t bus)
{
	snprintf(path, n, "%s/area-%u-%llx", s->dir, port, (unsigned long long)bus);
}

/* The table of DMA buffers of a port: written by its owner only. */
static void buf_register(struct sim_port *me, uint64_t bus, uint64_t len)
{
	int slot = -1;
	for (int i = 0; i < SIM_MAX_BUFS; i++) {
		if (atomic_load(&me->buf_len[i]) && atomic_load(&me->buf_bus[i]) == bus) {
			slot = i;
			break;
		}
		if (slot < 0 && !atomic_load(&me->buf_len[i]))
			slot = i;
	}
	if (slot < 0)
		return;
	atomic_store(&me->buf_len[slot], 0);
	atomic_store(&me->buf_bus[slot], bus);
	atomic_store(&me->buf_len[slot], len);
}

static void buf_unregister(struct sim_port *me, uint64_t bus)
{
	for (int i = 0; i < SIM_MAX_BUFS; i++)
		if (atomic_load(&me->buf_len[i]) && atomic_load(&me->buf_bus[i]) == bus)
			atomic_store(&me->buf_len[i], 0);
}

/* The buffer of port q that holds bus address addr. */
static int buf_find(struct sim_port *q, uint64_t addr, uint64_t *bus, uint64_t *len)
{
	for (int i = 0; i < SIM_MAX_BUFS; i++) {
		uint64_t l = atomic_load(&q->buf_len[i]), b = atomic_load(&q->buf_bus[i]);
		if (l && addr >= b && addr < b + l && atomic_load(&q->buf_len[i]) == l) {
			*bus = b;
			*len = l;
			return 1;
		}
	}
	return 0;
}

/* The host model of this process's port: RDMANY_SIM_CAPS for all ports, or
 * the entry "<port>:<model>" of a comma-separated list. */
static const char *caps_for(uint32_t port, char *buf, size_t n)
{
	const char *v = getenv("RDMANY_SIM_CAPS");
	if (!v || !*v)
		return NULL;
	if (!strchr(v, ':'))
		return v;
	while (*v) {
		char *end;
		unsigned long p = strtoul(v, &end, 0);
		size_t len = strcspn(v, ",");
		if (*end == ':' && p == port) {
			size_t m = len - (size_t)(end + 1 - v);
			if (m >= n)
				m = n - 1;
			memcpy(buf, end + 1, m);
			buf[m] = 0;
			return buf;
		}
		v += len;
		if (*v == ',')
			v++;
	}
	return NULL;
}

/* The simulation's own records (stores in flight, write-combining pieces, mappings, areas): it cannot go on
 * without one, and a NULL used later would read as a fault of the library. Out of memory ends the process. */
static void *sim_need(void *p)
{
	if (!p) {
		fprintf(stderr, "rdmany sim: out of memory\n");
		abort();
	}
	return p;
}

/* ---- wire model ----------------------------------------------------------- */

static void *wire_main(void *arg)
{
	struct sim_ep *s = arg;
	while (!atomic_load(&s->wire_stop)) {
		unsigned head = atomic_load(&s->wq_head);
		if (head == atomic_load(&s->wq_tail)) {
			rdmany_arch_pause();
			continue;
		}
		struct wire_item *it = s->wq[head % s->wq_cap];
		while (now_ns() < it->due_ns)
			rdmany_arch_pause();
		if (it->len == 8)
			__atomic_store_n((uint64_t *)it->dst, *(uint64_t *)it->data, __ATOMIC_RELEASE);
		else if (it->len == 4)
			__atomic_store_n((uint32_t *)it->dst, *(uint32_t *)it->data, __ATOMIC_RELEASE);
		else
			memcpy(it->dst, it->data, it->len);
		free(it);
		atomic_store(&s->wq_head, head + 1);
	}
	return NULL;
}

/* Queue one store for delivery. Lock held. */
static void wire_send(struct sim_ep *s, uint8_t *dst, const void *src, uint32_t len)
{
	while (atomic_load(&s->wq_tail) - atomic_load(&s->wq_head) >= s->wq_cap)
		rdmany_arch_pause();               /* the path is full: the store waits */
	struct wire_item *it = sim_need(malloc(sizeof(*it) + len));
	uint64_t now = now_ns();
	uint64_t serial = (uint64_t)((double)len * s->wire_ns_per_byte);
	uint64_t due = now + s->wire_fixed_ns + serial;
	if (due < s->wire_last_due + serial)
		due = s->wire_last_due + serial;        /* in order, at the link's rate */
	s->wire_last_due = due;
	it->due_ns = due;
	it->dst = dst;
	it->len = len;
	memcpy(it->data, src, len);
	unsigned tail = atomic_load(&s->wq_tail);
	s->wq[tail % s->wq_cap] = it;
	atomic_store(&s->wq_tail, tail + 1);
}

/* ---- write-combining model ------------------------------------------------- */

static void piece_deliver(struct sim_ep *s, unsigned i)
{
	struct sim_piece *p = &s->pieces[i];
	if (s->wire)
		wire_send(s, p->shared, p->shadow, p->len);
	else
		memcpy(p->shared, p->shadow, p->len);
	s->pieces[i] = s->pieces[--s->npieces];
}

static void sim_wc_copy(struct rdmany_link_ep *ep, void *dst, const void *src, size_t n)
{
	struct sim_ep *s = (struct sim_ep *)ep;
	struct sim_map *m;
	uint8_t *d = dst;

	for (m = s->maps; m; m = m->next)
		if (m->wc && d >= m->va && d + n <= m->va + m->len)
			break;
	if (!m) {
		fprintf(stderr, "rdmany sim: write-combining copy outside a write-combining mapping\n");
		abort();
	}
	memcpy(d, src, n);
	size_t unit = n > 65536 ? 4096 : SIM_LINE;
	if (s->wire && n > 512 && unit < 1024)
		unit = 1024;                    /* the wire thread costs time per piece: fewer, larger ones */
	lock(s);
	size_t off = (size_t)(d - m->va), end = off + n;
	while (off < end) {
		size_t stop = (off + unit) & ~(unit - 1);
		if (stop > end)
			stop = end;
		if (s->npieces == s->cap_pieces) {
			s->cap_pieces = s->cap_pieces ? s->cap_pieces * 2 : 64;
			s->pieces = sim_need(realloc(s->pieces, sizeof(*s->pieces) * s->cap_pieces));
		}
		struct sim_piece *p = &s->pieces[s->npieces++];
		p->shadow = m->va + off;
		p->shared = m->shared + off;
		p->len = (uint32_t)(stop - off);
		off = stop;
		/* A processor has a handful of write-combining buffers: older lines
		 * leave when new ones come, in no particular order. */
		while (s->npieces > SIM_WC_BUFFERS)
			piece_deliver(s, (unsigned)(rnd(s) % s->npieces));
	}
	unlock(s);
}

static void sim_fence(struct rdmany_link_ep *ep)
{
	struct sim_ep *s = (struct sim_ep *)ep;
	if (s->drop_fence)
		return;
	lock(s);
	while (s->npieces)
		piece_deliver(s, (unsigned)(rnd(s) % s->npieces));
	unlock(s);
}

static void sim_uc_store64(struct rdmany_link_ep *ep, void *dst, uint64_t v)
{
	struct sim_ep *s = (struct sim_ep *)ep;
	if (s->wire) {
		lock(s);
		wire_send(s, dst, &v, 8);
		unlock(s);
	} else {
		__atomic_store_n((uint64_t *)dst, v, __ATOMIC_RELEASE);
	}
}

static void sim_uc_store32(struct rdmany_link_ep *ep, void *dst, uint32_t v)
{
	struct sim_ep *s = (struct sim_ep *)ep;
	if (s->wire) {
		if (lock_maybe_exit(s))
			return;
		wire_send(s, dst, &v, 4);
		unlock(s);
	} else {
		__atomic_store_n((uint32_t *)dst, v, __ATOMIC_RELEASE);
	}
}

/* ---- open / close ------------------------------------------------------------ */

static int sim_open(const char *spec, struct rdmany_link_ep **out)
{
	struct sim_ep *s = calloc(1, sizeof(*s));
	const char *model = getenv("RDMANY_SIM_MODEL");
	const char *caps = NULL;
	char caps_buf[32];
	const char *wire = getenv("RDMANY_SIM_WIRE");
	const char *seed = getenv("RDMANY_SIM_SEED");

	if (!s)
		return -ENOMEM;
	if (!sim_env(s->dir, sizeof(s->dir))) {
		free(s);
		return -ENODEV;
	}
	s->fab = table_open(s->dir);
	if (!s->fab) {
		int rc = errno == EMFILE || errno == ENFILE ? -errno : -EIO;
		free(s);
		return rc;
	}
	uint32_t port = (uint32_t)strtoul(spec ? spec : "", NULL, 0);
	s->index = SIM_MAX_PORTS;
	for (unsigned i = 0; i < s->fab->nports; i++)
		if (s->fab->ports[i].port == port)
			s->index = i;
	if (s->index == SIM_MAX_PORTS) {
		fprintf(stderr, "rdmany sim: port %u is not in the table of %s\n", port, s->dir);
		free(s);
		return -ENODEV;
	}
	s->window = 1ull << s->fab->window_log2;
	caps = caps_for(port, caps_buf, sizeof(caps_buf));
	s->ep.ops = &rdmany_backend_shm;
	snprintf(s->ep.info.spec, sizeof(s->ep.info.spec), "%u", port);
	s->ep.info.bar_size = s->window * SIM_MAX_PORTS;
	s->ep.info.dma_page = (uint32_t)sysconf(_SC_PAGESIZE);
	s->ep.info.caps = RDMANY_CAP_CHOOSE_BUS | RDMANY_CAP_MAP_USER | RDMANY_CAP_MODELLED;
	if (model && !strcmp(model, "none"))
		s->ep.info.caps &= ~RDMANY_CAP_MODELLED;
	if (caps && strstr(caps, "nodirect"))
		s->ep.info.caps &= ~RDMANY_CAP_MAP_USER;
	if (caps && strstr(caps, "nochoose"))
		s->ep.info.caps &= ~(RDMANY_CAP_MAP_USER | RDMANY_CAP_CHOOSE_BUS);
	if (caps && (strstr(caps, "mac1") || strstr(caps, "mac2"))) {
		s->ep.info.caps &= ~(RDMANY_CAP_MAP_USER | RDMANY_CAP_CHOOSE_BUS);
		s->ep.info.caps |= RDMANY_CAP_ROTATE_RX;     /* as the macOS backend */
		s->ep.info.dma_page = SIM_MAC_PAGE;
		s->mac_model = strstr(caps, "mac2") ? 2 : 1;
	}
	s->rng = seed && *seed ? strtoull(seed, NULL, 0) : (now_ns() ^ ((uint64_t)getpid() << 20));
	if (!s->rng)
		s->rng = 0x9E3779B97F4A7C15ull;
	/* macOS models: the system places buffers 16 KiB past any large
	 * alignment, so that aligned areas need the over-allocation path */
	s->next_bus = s->mac_model ? 0x1000000000ull + SIM_MAC_PAGE : 0x1000000000ull;
	s->drop_fence = getenv("RDMANY_SIM_DROP_FENCE") && atoi(getenv("RDMANY_SIM_DROP_FENCE"));
	atomic_flag_clear(&s->lock);
	if (wire && *wire) {
		double rate = 0;
		const char *colon = strchr(wire, ':');
		s->wire_fixed_ns = strtoull(wire, NULL, 0);
		if (colon)
			rate = strtod(colon + 1, NULL);
		s->wire_ns_per_byte = rate > 0 ? 1e9 / rate : 0;
		s->wq_cap = 4096;
		s->wq = sim_need(calloc(s->wq_cap, sizeof(*s->wq)));
		s->wire = 1;
		s->ep.info.caps |= RDMANY_CAP_MODELLED;
		pthread_create(&s->wire_thread, NULL, wire_main, s);
	}
	struct sim_port *me = &s->fab->ports[s->index];
	for (unsigned k = 0; k < SIM_MAX_PORTS; k++) {
		atomic_store(&me->rx_ctrl[k], 0);
		atomic_store(&me->refusal[k], 0);
	}
	for (unsigned i = 0; i < SIM_MAX_BUFS; i++)
		atomic_store(&me->buf_len[i], 0);
	atomic_store(&me->host_state, 0);
	atomic_store(&me->pid, (uint32_t)getpid());
	atomic_store(&me->present, 1);
	bump_events(s->fab);
	*out = &s->ep;
	return 0;
}

static void sim_close(struct rdmany_link_ep *ep)
{
	struct sim_ep *s = (struct sim_ep *)ep;
	struct sim_port *me = &s->fab->ports[s->index];

	if (s->wire) {
		/* let queued stores land, then stop the wire */
		while (atomic_load(&s->wq_head) != atomic_load(&s->wq_tail))
			rdmany_arch_pause();
		atomic_store(&s->wire_stop, 1);
		pthread_join(s->wire_thread, NULL);
		free(s->wq);
	}
	for (unsigned k = 0; k < SIM_MAX_PORTS; k++)
		atomic_store(&me->rx_ctrl[k], 0);
	atomic_store(&me->present, 0);
	atomic_store(&me->pid, 0);
	bump_events(s->fab);
	while (s->maps) {
		struct sim_map *m = s->maps;
		s->maps = m->next;
		if (m->va != m->shared)
			munmap(m->va, m->len);
		munmap(m->shared, m->len);
		free(m);
	}
	while (s->areas) {
		struct sim_area *a = s->areas;
		s->areas = a->next;
		close(a->fd);
		free(a);
	}
	for (unsigned i = 0; i < RDMANY_RXPOOL_MAX; i++)
		if (s->sbuf[i].va)
			munmap(s->sbuf[i].va, s->sbuf[i].len);
	munmap(s->fab, sizeof(*s->fab));
	free(s->pieces);
	free(s);
}

/* ---- control page -------------------------------------------------------------- */

static int sim_ctl_read32(struct rdmany_link_ep *ep, uint32_t off, uint32_t *val)
{
	struct sim_ep *s = (struct sim_ep *)ep;
	struct sim_table *f = s->fab;
	struct sim_port *me = &f->ports[s->index];
	unsigned nslots = f->nports - 1;

	*val = 0;
	switch (off) {
	case RDMANY_CTL_MAGIC: *val = RDMANY_CTL_MAGIC_VALUE; return 0;
	case RDMANY_CTL_VERSION: *val = RDMANY_CTL_VERSION_VALUE; return 0;
	case RDMANY_CTL_PORT: *val = me->port; return 0;
	case RDMANY_CTL_GENERATION: *val = f->generation; return 0;
	case RDMANY_CTL_LAYOUT: *val = f->window_log2 | (nslots << 8) | (14u << 16); return 0;
	case RDMANY_CTL_LINK: *val = 3u | (4u << 4) | (1u << 12) | RDMANY_LINK_UP | RDMANY_LINK_CLEAN; return 0;
	case RDMANY_CTL_EVENTS: *val = atomic_load(&me->events); return 0;
	case RDMANY_CTL_HOST_STATE: *val = atomic_load(&me->host_state); return 0;
	case RDMANY_CTL_SCRATCH: *val = atomic_load(&me->scratch); return 0;
	default: break;
	}
	if (off < RDMANY_CTL_PEER_BASE || off >= RDMANY_CTL_PEER_BASE + RDMANY_CTL_PEER_STRIDE * RDMANY_CTL_MAX_SLOTS)
		return 0;
	unsigned k = (off - RDMANY_CTL_PEER_BASE) / RDMANY_CTL_PEER_STRIDE;
	unsigned reg = (off - RDMANY_CTL_PEER_BASE) % RDMANY_CTL_PEER_STRIDE;
	int qi = k < nslots ? slot_to_index(f, s->index, k) : -1;
	if (qi < 0) {
		*val = reg == RDMANY_PEER_PORT ? RDMANY_PEER_NONE : 0;
		return 0;
	}
	struct sim_port *q = &f->ports[qi];
	unsigned back = index_to_slot((unsigned)qi, s->index);
	switch (reg) {
	case RDMANY_PEER_PORT: *val = q->port; break;
	case RDMANY_PEER_STATE: {
		uint32_t v = RDMANY_PS_LINKS_CLEAN;
		int present = port_alive(q);
		int peer_reg = present && (atomic_load(&q->rx_ctrl[back]) & RDMANY_RX_COMMIT);
		int my_reg = (atomic_load(&me->rx_ctrl[k]) & RDMANY_RX_COMMIT) != 0;
		if (present) v |= RDMANY_PS_PRESENT;
		if (peer_reg) v |= RDMANY_PS_PEER_REGISTERED | RDMANY_PS_WINDOW;
		if (my_reg) v |= RDMANY_PS_REGISTERED;
		if (my_reg && present) v |= RDMANY_PS_REVERSE;
		v |= atomic_load(&me->refusal[k]) << 8;
		*val = v;
		break;
	}
	case RDMANY_PEER_RX_ADDR_LO: *val = (uint32_t)atomic_load(&me->rx_addr[k]); break;
	case RDMANY_PEER_RX_ADDR_HI: *val = (uint32_t)(atomic_load(&me->rx_addr[k]) >> 32); break;
	case RDMANY_PEER_RX_CTRL: *val = atomic_load(&me->rx_ctrl[k]); break;
	default: break;
	}
	return 0;
}

static int sim_ctl_write32(struct rdmany_link_ep *ep, uint32_t off, uint32_t val)
{
	struct sim_ep *s = (struct sim_ep *)ep;
	struct sim_table *f = s->fab;
	struct sim_port *me = &f->ports[s->index];
	unsigned nslots = f->nports - 1;

	if (off == RDMANY_CTL_HOST_STATE) {
		atomic_store(&me->host_state, val & 1);
		if (!(val & 1)) {
			for (unsigned k = 0; k < SIM_MAX_PORTS; k++)
				atomic_store(&me->rx_ctrl[k], 0);
			bump_events(f);
		}
		return 0;
	}
	if (off == RDMANY_CTL_SCRATCH) {
		atomic_store(&me->scratch, val);
		return 0;
	}
	if (off < RDMANY_CTL_PEER_BASE || off >= RDMANY_CTL_PEER_BASE + RDMANY_CTL_PEER_STRIDE * nslots)
		return 0;                       /* read-only or absent: ignored */
	unsigned k = (off - RDMANY_CTL_PEER_BASE) / RDMANY_CTL_PEER_STRIDE;
	unsigned reg = (off - RDMANY_CTL_PEER_BASE) % RDMANY_CTL_PEER_STRIDE;
	uint64_t addr = atomic_load(&me->rx_addr[k]);
	switch (reg) {
	case RDMANY_PEER_RX_ADDR_LO: atomic_store(&me->rx_addr[k], (addr & ~0xFFFFFFFFull) | val); break;
	case RDMANY_PEER_RX_ADDR_HI: atomic_store(&me->rx_addr[k], (addr & 0xFFFFFFFFull) | ((uint64_t)val << 32)); break;
	case RDMANY_PEER_RX_CTRL:
		if (val & RDMANY_RX_COMMIT) {
			unsigned log2 = val & 0xFF;
			uint32_t refusal = 0;
			if (log2 < 12 || log2 > f->window_log2)
				refusal = RDMANY_REFUSE_SIZE;
			else if (addr & ((1ull << log2) - 1))
				refusal = RDMANY_REFUSE_ALIGN;
			atomic_store(&me->refusal[k], refusal);
			atomic_store(&me->rx_ctrl[k], refusal ? 0 : val);
		} else {
			atomic_store(&me->refusal[k], 0);
			atomic_store(&me->rx_ctrl[k], 0);
		}
		bump_events(f);
		break;
	default: break;
	}
	return 0;
}

/* ---- mappings -------------------------------------------------------------------- */

static void *sim_map(struct sim_ep *s, uint64_t off, size_t len, int wc)
{
	struct sim_table *f = s->fab;
	uint64_t k1 = off >> f->window_log2;
	uint64_t rel = off & (s->window - 1);
	char path[256];

	if (k1 < 1 || rel + len > s->window)
		return NULL;
	int qi = slot_to_index(f, s->index, (unsigned)(k1 - 1));
	if (qi < 0)
		return NULL;
	struct sim_port *q = &f->ports[qi];
	unsigned back = index_to_slot((unsigned)qi, s->index);
	uint32_t ctrl = atomic_load(&q->rx_ctrl[back]);
	if (!(ctrl & RDMANY_RX_COMMIT))
		return NULL;                    /* no trap installed: nothing to map */
	uint64_t addr = atomic_load(&q->rx_addr[back]), reg = 1ull << (ctrl & 0xFF), bbus = 0, blen = 0;
	if (!buf_find(q, addr, &bbus, &blen))
		return NULL;
	/* File-backed from the registered address up to the registered size (and
	 * the buffer's end); inaccessible beyond, like an address no trap covers. */
	uint64_t start = addr - bbus + rel;
	size_t part = 0;
	if (rel < reg && start < blen) {
		uint64_t room = reg - rel < blen - start ? reg - rel : blen - start;
		part = (size_t)(room < len ? room : len);
	}
	area_path(s, path, sizeof(path), q->port, bbus);
	int fd = open(path, O_RDWR);
	if (fd < 0) {
		sim_fd_short(path, errno);      /* said when no descriptor could be had; the window then fails to map */
		return NULL;
	}
	uint8_t *shared = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (shared != MAP_FAILED && part &&
	    mmap(shared, part, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, (off_t)start) == MAP_FAILED) {
		munmap(shared, len);
		shared = MAP_FAILED;
	}
	close(fd);
	if (shared == MAP_FAILED)
		return NULL;
	struct sim_map *m = sim_need(calloc(1, sizeof(*m)));
	m->shared = shared;
	m->va = shared;
	m->len = len;
	m->wc = wc;
	if (wc && (s->ep.info.caps & RDMANY_CAP_MODELLED)) {
		m->va = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (m->va == MAP_FAILED) {
			munmap(shared, len);
			free(m);
			return NULL;
		}
	}
	lock(s);
	m->next = s->maps;
	s->maps = m;
	unlock(s);
	return m->va;
}

static void *sim_map_uc(struct rdmany_link_ep *ep, uint64_t off, size_t len)
{
	return sim_map((struct sim_ep *)ep, off, len, 0);
}

static void *sim_map_wc(struct rdmany_link_ep *ep, uint64_t off, size_t len)
{
	return sim_map((struct sim_ep *)ep, off, len, 1);
}

static void sim_unmap(struct rdmany_link_ep *ep, void *va, size_t len)
{
	struct sim_ep *s = (struct sim_ep *)ep;
	(void)len;
	sim_fence(ep);
	while (s->wire && atomic_load(&s->wq_head) != atomic_load(&s->wq_tail))
		rdmany_arch_pause();               /* stores still on the wire land first */
	lock(s);
	for (struct sim_map **pm = &s->maps; *pm; pm = &(*pm)->next) {
		struct sim_map *m = *pm;
		if (m->va != va)
			continue;
		*pm = m->next;
		if (m->va != m->shared)
			munmap(m->va, m->len);
		munmap(m->shared, m->len);
		free(m);
		break;
	}
	unlock(s);
}

/* The area whose window range holds bus. */
static struct sim_area *area_for(struct sim_ep *s, uint64_t bus)
{
	for (struct sim_area *a = s->areas; a; a = a->next)
		if (bus >= a->bus && bus < a->bus + s->window)
			return a;
	return NULL;
}

/* rxpool's buffer source in the macOS models: the system places buffer
 * `index`; the ABI 2 driver aligns it as asked, the ABI 1 driver does not. A
 * buffer of the same index is replaced (its memory and address go away). */
static int sim_buf_get(void *ctx, unsigned index, size_t len, size_t align, struct rdmany_rxbuf *out)
{
	struct sim_ep *s = ctx;
	struct sim_port *me = &s->fab->ports[s->index];
	char path[256];
	struct stat st;

	if (index >= RDMANY_RXPOOL_MAX || len > SIM_MAC_MAX_BUF + (s->mac_model == 2 ? align : 0))
		return -EINVAL;
	if (s->sbuf[index].va) {
		buf_unregister(me, s->sbuf[index].bus);
		munmap(s->sbuf[index].va, s->sbuf[index].len);
		s->sbuf[index].va = NULL;
	}
	uint64_t b = s->next_bus;
	if (s->mac_model == 2)
		b = (b + align - 1) & ~((uint64_t)align - 1);
	s->next_bus = ((b + len + 0xFFFFFull) & ~0xFFFFFull) + SIM_MAC_PAGE;   /* next one off alignment again */
	area_path(s, path, sizeof(path), me->port, b);
	int fd = open(path, O_RDWR | O_CREAT, 0600);
	if (fd < 0 && (errno == EMFILE || errno == ENFILE))
		return sim_fd_short(path, errno);
	/* never shrink a file a peer of an earlier process may still map */
	if (fd < 0 || fstat(fd, &st) || (st.st_size < (off_t)len && ftruncate(fd, (off_t)len))) {
		if (fd >= 0)
			close(fd);
		return -EIO;
	}
	void *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (m == MAP_FAILED)
		return -ENOMEM;
	memset(m, 0, len);
	buf_register(me, b, len);
	s->sbuf[index].va = m;
	s->sbuf[index].len = len;
	s->sbuf[index].bus = b;
	out->va = m;
	out->bus = b;
	out->len = len;
	return 0;
}

static const struct rdmany_rxpool_ops sim_pool_ops = { .buf_get = sim_buf_get };

static int sim_rx_alloc(struct rdmany_link_ep *ep, size_t len, size_t align, uint64_t want_bus, void **va, uint64_t *bus)
{
	struct sim_ep *s = (struct sim_ep *)ep;
	struct sim_port *me = &s->fab->ports[s->index];
	uint64_t b = want_bus;
	char path[256];

	if (s->mac_model) {
		if (!s->pool_ready) {
			unsigned nslots = s->fab->nports > 1 ? s->fab->nports - 1 : 1;
			rdmany_rxpool_init(&s->pool, &sim_pool_ops, s, s->mac_model == 1 ? RDMANY_RXPOOL_SPLIT : RDMANY_RXPOOL_PER_AREA,
					s->mac_model == 1 ? nslots : RDMANY_RXPOOL_MAX, SIM_MAC_PAGE, SIM_MAC_MAX_BUF, "rdmany sim");
			s->pool_ready = 1;
		}
		return rdmany_rxpool_alloc(&s->pool, len, align, va, bus);
	}
	if (len > s->window)
		return -EINVAL;
	if (!(ep->info.caps & RDMANY_CAP_CHOOSE_BUS) || !b) {
		/* the system chooses: aligned as asked and no more, as on a host
		 * whose IOMMU allocates */
		b = s->next_bus + (align < s->window ? align : 0);
		b = (b + align - 1) & ~((uint64_t)align - 1);
		s->next_bus = (b + 2 * s->window) & ~(s->window - 1);
	}
	/* The registered address names the file. A file left by an earlier
	 * process of this port is reused, so that a peer's mapping of it stays
	 * valid across a restart, as a window does on the card. */
	area_path(s, path, sizeof(path), me->port, b);
	int fd = open(path, O_RDWR | O_CREAT, 0600);
	if (fd < 0 && (errno == EMFILE || errno == ENFILE))
		return sim_fd_short(path, errno);
	if (fd < 0 || ftruncate(fd, (off_t)s->window)) {
		if (fd >= 0)
			close(fd);
		return -EIO;
	}
	void *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) {
		close(fd);
		return -ENOMEM;
	}
	memset(m, 0, len);
	buf_register(me, b, s->window);
	struct sim_area *a = sim_need(calloc(1, sizeof(*a)));
	a->bus = b;
	a->fd = fd;
	lock(s);
	a->next = s->areas;
	s->areas = a;
	unlock(s);
	*va = m;
	*bus = b;
	return 0;
}

static void sim_rx_free(struct rdmany_link_ep *ep, void *va, size_t len, uint64_t bus)
{
	struct sim_ep *s = (struct sim_ep *)ep;
	(void)bus;
	if (s->mac_model) {
		rdmany_rxpool_free(&s->pool, va);      /* the buffer stays until close, as with the driver */
		return;
	}
	munmap(va, len);
}

static int sim_rx_map_user(struct rdmany_link_ep *ep, void *va, size_t len, uint64_t bus)
{
	struct sim_ep *s = (struct sim_ep *)ep;
	struct sim_user *u;
	int rc = 0;

	/* The transport calls this under a per-peer lock only, and the lists are
	 * the endpoint's: two threads posting toward two peers meet here. */
	lock(s);
	struct sim_area *a = area_for(s, bus);
	if (!a) {
		rc = -EINVAL;
		goto out;
	}
	/* One mapping per buffer in the simulation: the caller's pages are
	 * replaced by pages of the area's file. */
	for (u = s->users; u; u = u->next)
		if ((uint8_t *)va < (uint8_t *)u->va + u->len && (uint8_t *)u->va < (uint8_t *)va + len) {
			rc = -EBUSY;
			goto out;
		}
	off_t off = (off_t)(bus - a->bus);
	if (pwrite(a->fd, va, len, off) != (ssize_t)len) {
		rc = -EIO;
		goto out;
	}
	if (mmap(va, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, a->fd, off) == MAP_FAILED) {
		rc = -errno;
		goto out;
	}
	u = sim_need(calloc(1, sizeof(*u)));
	u->va = va;
	u->len = len;
	u->next = s->users;
	s->users = u;
out:
	unlock(s);
	return rc;
}

static int sim_rx_unmap_user(struct rdmany_link_ep *ep, void *va, size_t len, uint64_t bus)
{
	struct sim_ep *s = (struct sim_ep *)ep;
	struct sim_user *found = NULL;
	(void)bus;
	lock(s);
	for (struct sim_user **pu = &s->users; *pu; pu = &(*pu)->next) {
		if ((*pu)->va == va) {
			found = *pu;
			*pu = found->next;
			break;
		}
	}
	unlock(s);
	if (!found)
		return -ENOENT;
	free(found);
	void *keep = malloc(len);
	if (keep)
		memcpy(keep, va, len);
	if (mmap(va, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
		free(keep);
		return -errno;
	}
	if (keep) {
		memcpy(va, keep, len);
		free(keep);
	}
	return 0;
}

const struct rdmany_backend_ops rdmany_backend_shm = {
	.name = "shm",
	.enumerate = sim_enumerate,
	.open = sim_open,
	.close = sim_close,
	.ctl_read32 = sim_ctl_read32,
	.ctl_write32 = sim_ctl_write32,
	.map_uc = sim_map_uc,
	.map_wc = sim_map_wc,
	.unmap = sim_unmap,
	.rx_alloc = sim_rx_alloc,
	.rx_free = sim_rx_free,
	.rx_map_user = sim_rx_map_user,
	.rx_unmap_user = sim_rx_unmap_user,
	.wc_copy = sim_wc_copy,
	.fence = sim_fence,
	.uc_store64 = sim_uc_store64,
	.uc_store32 = sim_uc_store32,
};
