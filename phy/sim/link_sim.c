// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * link_sim.c - a simulated frame link (rdmany/link.h): two processes on
 * one machine, one shared file per direction of a cable.
 *
 *   RDMANY_SIM=<directory>:<port>[,<port>...]   the ends this process holds
 *   RDMANY_SIM_GROUP=a,b[,c,d...]               the cables: a with b, c with d
 *                                                (default 1,2)
 *
 * A direction is a ring of LSIM_SLOTS frames in a file <directory>/tb-<from>-<to>.
 * The sender writes frame n into slot n % LSIM_SLOTS and then publishes n + 1:
 * as on the real link, a slot is reused whether the receiver has read it or
 * not, so a sender that leaves the receiver's window overwrites frames. The
 * receiver sees that (more frames published than slots since its last read)
 * and reports the link broken; the tests therefore fail on any flow-control
 * mistake of the backend. A receiver starts at the frame count it finds:
 * frames sent before it listened are lost, as on the cable.
 * peer_gone: the sender's process id is in its ring's header.
 * A link named "<port>@<tag>" is one more pair of rings on the same cable
 * (files tb-<from>-<to>.<tag>): the lanes of link_stripe.c.
 *
 * Zero copy is modelled so that the backend's side of it runs in the tests:
 *   RDMANY_SIM_R2_COSTS=1 the link has RDMANY_LINK_CAP_R2_COSTS: stage R2 off by
 *                          default on it (backend_link.c), as on a join of cables
 *                          or Apple's Thunderbolt 5 link (tests)
 *   RDMANY_SIM_HWFC=1     the link holds a sender back instead of
 *                          overwriting (the receiver publishes what it has
 *                          read), as a host interface with end-to-end flow
 *                          control does: capability RDMANY_LINK_CAP_HWFC
 *   RDMANY_SIM_POSTED=N   frames the receiver has already "given a buffer"
 *                          when a placement is announced (default 31): those
 *                          still arrive in the ring's slots, the later ones
 *                          are put in the caller's memory by this driver (a
 *                          copy here; the controller's own write on a cable)
 * Frames sent with tx_raw are copied into the ring straight from the caller's
 * registered memory.
 *
 * Faults of a lane, for the tests of link_stripe.c (a list of tags, the text
 * after "@"; "-" names the plain link):
 *   RDMANY_SIM_REFUSE=11[,12]   opening that lane fails with EBUSY, as when
 *                                another process holds the ring pair
 *   RDMANY_SIM_MUTE=11[:MS]     what this end sends on that lane is dropped
 *                                (for its first MS milliseconds after the open,
 *                                or for ever): a lane that carries nothing
 *                                toward the peer, as a stalled transmit ring
 *   RDMANY_SIM_LAG=11:US        what this end sends on that lane reaches the
 *                                peer US microseconds after it was sent, in
 *                                order: a lane behind the others, so that units
 *                                come early on them (two host-interface rings
 *                                out of step)
 * Faults on the frames that reach this end, for the tests of stage R2
 * (backend_link.c; the lists are rdmany/link_fault.h's, counted over the process's
 * simulated links):
 *   RDMANY_SIM_DAMAGE=<list>    such a frame is reported damaged (rx_next,
 *                                -EBADMSG), as a descriptor that says CRC
 *   RDMANY_SIM_DROP=<list>      such a frame never arrives
 * A damaged frame is reported in its place, so the link has RDMANY_LINK_CAP_R2.
 * Frames of the peer's that were meant for an earlier process of this end, for
 * the tests of a stale frame in a fresh lane (a lane torn down and made anew
 * receives what the peer still held for the lane's previous owner):
 *   RDMANY_SIM_RECORD=<path>    every frame this end receives on a lane is
 *                                also appended to <path>.<tag> ("-": the plain
 *                                link), up to LSIM_REC_MAX of them
 *   RDMANY_SIM_STALE=<path>:<after>[:<count>]  a later process hands out, on
 *                                the same lane, the last <count> frames kept
 *                                there (default 8) as if they had just arrived:
 *                                at its first poll when <after> is 0 (before
 *                                its hello exchange), else once <after> frames
 *                                have arrived on the process's simulated links
 *                                (any lane: a second lane's stale frames then
 *                                come in the middle of the first one's stream)
 *                                and the lane has been idle for 2 ms (between
 *                                two units, never inside one). Said at the open
 *                                and at the close
 * The tests' hooks, for a process whose lanes are open already (the peer that
 * stays): lsim_debug_record_stop() ends RDMANY_SIM_RECORD in the process, and
 * lsim_debug_stale_arm(path, tag, count) hands out, on the lane of that tag, at
 * its next idle point (2 ms with nothing, between two units), the last <count>
 * frames kept in <path>.<tag> (declared by the tests).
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

#include "rdmany/link_fault.h"
#include "rdmany/link.h"

#define LSIM_MAGIC   0x4C425453u         /* "STBL" */

static struct tbf g_tbs_damage, g_tbs_drop;    /* RDMANY_SIM_DAMAGE, RDMANY_SIM_DROP (read at the first open) */
static pthread_once_t g_tbs_faults_once = PTHREAD_ONCE_INIT;

static void lsim_faults_read(void)
{
	tbf_parse(&g_tbs_damage, "RDMANY_SIM_DAMAGE");
	tbf_parse(&g_tbs_drop, "RDMANY_SIM_DROP");
}
#define LSIM_SLOTS   256u
#define LSIM_HDR     4096u
#define LSIM_REGS    64

struct lsim_ring {
	_Atomic uint32_t magic;
	uint32_t slots;
	_Atomic uint64_t prod;          /* frames published */
	_Atomic uint32_t writer_pid;
	uint32_t pad0;
	_Atomic uint64_t cons;          /* frames the reader has taken (RDMANY_SIM_HWFC) */
	uint32_t pad[8];
	uint32_t len[LSIM_SLOTS];
	uint64_t due[LSIM_SLOTS];        /* not 0: the frame is not seen before then (CLOCK_MONOTONIC ns; RDMANY_SIM_LAG) */
};

_Static_assert(sizeof(struct lsim_ring) <= LSIM_HDR, "ring header");

struct lsim {
	struct rdmany_link_end l;
	struct lsim_ring *tx, *rx;
	uint64_t rd;                    /* frames read from rx */
	uint8_t *stage;                 /* the burst under construction */
	int staged;
	int hwfc;
	uint32_t posted;
	struct { uint8_t *va; size_t len; int rx, uses; } reg[LSIM_REGS];
	uint8_t *place_va;              /* frames place_first .. place_first + place_n - 1 belong at place_va + i * RDMANY_LINK_FRAME */
	uint64_t place_first, place_steer;
	uint32_t place_n;
	int mute;                       /* RDMANY_SIM_MUTE names this lane: what it sends is dropped ... */
	uint64_t mute_until;            /* ... until then (CLOCK_MONOTONIC ns; 0: for ever) */
	uint64_t st_muted;
	uint64_t lag_ns;                /* RDMANY_SIM_LAG names this lane: what it sends is seen this much later */
	int rec_fd;                     /* RDMANY_SIM_RECORD: the file this lane's received frames go to; -1: none */
	uint64_t rec_n;
	uint8_t *stale;                 /* RDMANY_SIM_STALE: the frames to hand out, RDMANY_LINK_FRAME apart */
	uint32_t *stale_len;
	uint32_t stale_n, stale_i;      /* frames loaded, handed out */
	uint64_t stale_after;           /* after that many frames received by the process (g_tbs_rx_total) */
	uint64_t idle_since;            /* the lane found empty since then (ns; 0: not empty at the last poll) */
	unsigned arm_gen;               /* the arming of lsim_debug_stale_arm() this lane has looked at */
};

#define LSIM_REC_MAX     4096u           /* frames RDMANY_SIM_RECORD keeps per lane */
static _Atomic uint64_t g_tbs_rx_total;        /* frames received on the process's simulated links (RDMANY_SIM_STALE) */
static _Atomic int g_tbs_rec_stopped;           /* lsim_debug_record_stop() */
static _Atomic unsigned g_tbs_arm_gen;          /* lsim_debug_stale_arm(): its arming, read by every lane at its polls */
static char g_tbs_arm_path[400], g_tbs_arm_tag[16];
static uint32_t g_tbs_arm_count;
#define LSIM_STALE_IDLE  2000000ull      /* ns: the lane idle this long before stale frames go in (RDMANY_SIM_STALE) */

static uint64_t lsim_now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Does the list in variable `name` ("11,12", "11:300") name the lane of tag `tag` (NULL: the plain link)?
 * *ms gets the number after ":" (0 when none). */
static int lsim_fault(const char *name, const char *tag, unsigned long *ms)
{
	const char *v = getenv(name);
	const char *want = tag ? tag : "-";
	size_t wl = strlen(want);

	*ms = 0;
	while (v && *v) {
		size_t k = strcspn(v, ",:");
		int hit = k == wl && !strncmp(v, want, wl);
		v += k;
		if (*v == ':') {
			unsigned long m = strtoul(v + 1, (char **)&v, 0);
			if (hit)
				*ms = m;
		}
		if (hit)
			return 1;
		if (*v == ',')
			v++;
	}
	return 0;
}

static size_t ring_bytes(void)
{
	return LSIM_HDR + (size_t)LSIM_SLOTS * RDMANY_LINK_FRAME;
}

static uint8_t *slot_of(struct lsim_ring *r, uint64_t n)
{
	return (uint8_t *)r + LSIM_HDR + (size_t)(n % LSIM_SLOTS) * RDMANY_LINK_FRAME;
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

static int lsim_enumerate(char specs[][RDMANY_SPEC_MAX], int max)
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

/* The other end of the cable of `port`, and the cable's number; -1 if none. */
static int cable_of(uint32_t port, uint32_t *peer, uint32_t *cable)
{
	const char *g = getenv("RDMANY_SIM_GROUP");
	long v[16];
	int n = 0;
	if (!g || !*g)
		g = "1,2";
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
		int j = i ^ 1;
		if (j >= n)
			return -1;
		*peer = (uint32_t)v[j];
		*cable = (uint32_t)(i / 2);
		return 0;
	}
	return -1;
}

/* A file descriptor could not be had (EMFILE: this process's limit; ENFILE: the system's): one line that names it,
 * with the limit, and the errno for the caller to pass on, never EIO. Any other errno: returned as it is. */
static int lsim_fd_short(const char *what, int err)
{
	struct rlimit rl;

	if (err != EMFILE && err != ENFILE)
		return -err;
	if (getrlimit(RLIMIT_NOFILE, &rl))
		rl.rlim_cur = 0;
	if (err == EMFILE)
		fprintf(stderr, "rdmany: simulated link: %s: %s (EMFILE): this process has no file descriptor left (soft limit %llu, ulimit -n); "
			"a simulated cable holds none while it is open, it needs one for a moment at its open\n", what, strerror(err), (unsigned long long)rl.rlim_cur);
	else
		fprintf(stderr, "rdmany: simulated link: %s: %s (ENFILE): the system has no open file left (fs.file-max)\n", what,
			strerror(err));
	return -err;
}

/* `tag` (the text after "@" in a link's name, or NULL) names one more pair of rings on the same cable. NULL with
 * errno set: a descriptor that could not be had is said (lsim_fd_short). */
static struct lsim_ring *ring_open(const char *dir, uint32_t from, uint32_t to, const char *tag)
{
	char path[256];
	snprintf(path, sizeof(path), "%s/tb-%u-%u%s%s", dir, from, to, tag ? "." : "", tag ? tag : "");
	mkdir(dir, 0700);
	int fd = open(path, O_RDWR | O_CREAT, 0600);
	if (fd < 0) {
		int err = errno;
		lsim_fd_short(path, err);
		errno = err;
		return NULL;
	}
	flock(fd, LOCK_EX);
	if (ftruncate(fd, (off_t)ring_bytes())) {
		close(fd);
		return NULL;
	}
	struct lsim_ring *r = mmap(NULL, ring_bytes(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (r != MAP_FAILED && atomic_load(&r->magic) != LSIM_MAGIC) {
		r->slots = LSIM_SLOTS;
		atomic_store(&r->magic, LSIM_MAGIC);
	}
	flock(fd, LOCK_UN);
	close(fd);
	return r == MAP_FAILED ? NULL : r;
}

static void lsim_close(struct rdmany_link_end *l)
{
	struct lsim *s = (struct lsim *)l;
	if (s->st_muted)
		fprintf(stderr, "rdmany: simulated link: %s: %llu frames dropped (RDMANY_SIM_MUTE)\n", s->l.spec,
			(unsigned long long)s->st_muted);
	if (s->tx) {
		atomic_store(&s->tx->writer_pid, 0);
		munmap(s->tx, ring_bytes());
	}
	if (s->rx)
		munmap(s->rx, ring_bytes());
	if (s->stale_n)
		fprintf(stderr, "rdmany: simulated link: %s: %u of %u stale frames handed out (RDMANY_SIM_STALE)\n", s->l.spec,
			s->stale_i, s->stale_n);
	if (s->rec_fd >= 0)
		close(s->rec_fd);
	free(s->stale);
	free(s->stale_len);
	free(s->stage);
	free(s);
}

/* RDMANY_SIM_RECORD and RDMANY_SIM_STALE (the file's head): the lane's file name, <path>.<tag> */
static void lsim_rec_name(char *out, size_t n, const char *path, const char *tag)
{
	snprintf(out, n, "%s.%s", path, tag ? tag : "-");
}

static void lsim_rec_open(struct lsim *s, const char *tag)
{
	const char *path = getenv("RDMANY_SIM_RECORD");
	char name[512];

	s->rec_fd = -1;
	if (!path || !*path)
		return;
	lsim_rec_name(name, sizeof(name), path, tag);
	s->rec_fd = open(name, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
	if (s->rec_fd < 0)
		fprintf(stderr, "rdmany: simulated link: %s: RDMANY_SIM_RECORD: %s cannot be opened\n", s->l.spec, name);
}

static void lsim_rec_put(struct lsim *s, const uint8_t *data, uint32_t len)
{
	if (s->rec_fd < 0 || s->rec_n >= LSIM_REC_MAX || len > RDMANY_LINK_FRAME ||
	    atomic_load_explicit(&g_tbs_rec_stopped, memory_order_relaxed))
		return;
	uint8_t rec[4 + RDMANY_LINK_FRAME];
	memcpy(rec, &len, 4);
	memcpy(rec + 4, data, len);
	if (write(s->rec_fd, rec, 4 + (size_t)len) == (ssize_t)(4 + len))
		s->rec_n++;
}

/* the last <count> frames of the lane's record file <path>.<tag>, handed out once `after` frames have arrived */
static void lsim_stale_file(struct lsim *s, const char *path, const char *tag, unsigned long after, unsigned long count)
{
	char name[512];

	lsim_rec_name(name, sizeof(name), path, tag);
	FILE *f = fopen(name, "rb");
	if (!f)
		return;                         /* nothing kept for this lane */
	uint32_t *lens = calloc(LSIM_REC_MAX, sizeof(*lens));
	uint8_t *all = malloc((size_t)LSIM_REC_MAX * RDMANY_LINK_FRAME);
	uint32_t n = 0, len;
	while (lens && all && n < LSIM_REC_MAX && fread(&len, 4, 1, f) == 1 && len <= RDMANY_LINK_FRAME &&
	       fread(all + (size_t)n * RDMANY_LINK_FRAME, 1, len, f) == len)
		lens[n++] = len;
	fclose(f);
	if (!lens || !all || !n) {
		free(lens);
		free(all);
		return;
	}
	uint32_t first = count < n ? n - (uint32_t)count : 0;
	s->stale_n = n - first;
	s->stale = all;
	s->stale_len = lens;
	memmove(all, all + (size_t)first * RDMANY_LINK_FRAME, (size_t)s->stale_n * RDMANY_LINK_FRAME);
	memmove(lens, lens + first, (size_t)s->stale_n * sizeof(*lens));
	s->stale_after = after;
	fprintf(stderr, "rdmany: simulated link: %s: %u stale frames to hand out %s (RDMANY_SIM_STALE)\n", s->l.spec,
		s->stale_n, after ? "between two units" : "at the next poll");
}

/* RDMANY_SIM_STALE=<path>:<after>[:<count>] at the open */
static void lsim_stale_load(struct lsim *s, const char *tag)
{
	const char *v = getenv("RDMANY_SIM_STALE"), *colon;
	char path[400];
	unsigned long after = 0, count = 8;

	if (!v || !*v || !(colon = strchr(v, ':')) || (size_t)(colon - v) >= sizeof(path))
		return;
	memcpy(path, v, (size_t)(colon - v));
	path[colon - v] = 0;
	after = strtoul(colon + 1, (char **)&colon, 0);
	if (*colon == ':')
		count = strtoul(colon + 1, NULL, 0);
	lsim_stale_file(s, path, tag, after, count);
}

void lsim_debug_record_stop(void);
void lsim_debug_stale_arm(const char *path, const char *tag, uint32_t count);

void lsim_debug_record_stop(void)
{
	atomic_store(&g_tbs_rec_stopped, 1);
}

void lsim_debug_stale_arm(const char *path, const char *tag, uint32_t count)
{
	snprintf(g_tbs_arm_path, sizeof(g_tbs_arm_path), "%s", path);
	snprintf(g_tbs_arm_tag, sizeof(g_tbs_arm_tag), "%s", tag ? tag : "-");
	g_tbs_arm_count = count;
	atomic_fetch_add_explicit(&g_tbs_arm_gen, 1, memory_order_release);
}

/* a lane's poll: an arming of lsim_debug_stale_arm() for this lane's tag, not looked at yet */
static void lsim_stale_armed(struct lsim *s)
{
	const char *at = strchr(s->l.spec, '@');
	unsigned gen = atomic_load_explicit(&g_tbs_arm_gen, memory_order_acquire);

	if (gen == s->arm_gen)
		return;
	s->arm_gen = gen;
	if (strcmp(at ? at + 1 : "-", g_tbs_arm_tag) || s->stale_i < s->stale_n)
		return;
	free(s->stale);
	free(s->stale_len);
	s->stale = NULL;
	s->stale_len = NULL;
	s->stale_n = s->stale_i = 0;
	lsim_stale_file(s, g_tbs_arm_path, at ? at + 1 : NULL, 1, g_tbs_arm_count);     /* between two units */
}

static int lsim_open(const char *spec, struct rdmany_link_end **out)
{
	char dir[200];
	struct lsim *s = calloc(1, sizeof(*s));
	uint32_t port = (uint32_t)strtoul(spec, NULL, 0), peer = 0, cable = 0;
	const char *tag = strchr(spec, '@');

	if (!s)
		return -ENOMEM;
	s->rec_fd = -1;
	if (!sim_env(dir, sizeof(dir)) || cable_of(port, &peer, &cable)) {
		fprintf(stderr, "rdmany: simulated link: port %u has no cable in RDMANY_SIM_GROUP\n", port);
		free(s);
		return -ENODEV;
	}
	tag = tag && tag[1] ? tag + 1 : NULL;
	unsigned long ms;
	if (lsim_fault("RDMANY_SIM_REFUSE", tag, &ms)) {
		fprintf(stderr, "rdmany: simulated link: %s: refused (RDMANY_SIM_REFUSE)\n", spec);
		free(s);
		return -EBUSY;
	}
	if (lsim_fault("RDMANY_SIM_MUTE", tag, &ms)) {
		s->mute = 1;
		s->mute_until = ms ? lsim_now() + ms * 1000000ull : 0;
	}
	if (lsim_fault("RDMANY_SIM_LAG", tag, &ms))
		s->lag_ns = (uint64_t)ms * 1000ull;     /* the number is in microseconds here */
	s->l.ops = &rdmany_link_sim;
	snprintf(s->l.spec, sizeof(s->l.spec), "%u%s%s", port, tag ? "@" : "", tag ? tag : "");
	s->l.port = port;
	s->l.peer_port = peer;
	s->l.cable_id = cable;
	s->l.rx_window = LSIM_SLOTS - 8;
	s->l.speed = 4;
	const char *v = getenv("RDMANY_SIM_HWFC");
	s->hwfc = v && atoi(v);
	s->posted = (v = getenv("RDMANY_SIM_POSTED")) && *v ? (uint32_t)strtoul(v, NULL, 0) : 31;
	/* rings that add (link.h): the lanes of link_stripe.c are held and used at both ends, so that the suites run
	 * the two-lane path */
	s->l.caps = RDMANY_LINK_CAP_RAW | RDMANY_LINK_CAP_PLACE | RDMANY_LINK_CAP_RINGS_ADD | (s->hwfc ? RDMANY_LINK_CAP_HWFC : 0) | RDMANY_LINK_CAP_R2;
	if ((v = getenv("RDMANY_SIM_R2_COSTS")) && atoi(v))
		s->l.caps |= RDMANY_LINK_CAP_R2_COSTS;  /* tests: a link on which stage R2 is off by default (link.h) */
	pthread_once(&g_tbs_faults_once, lsim_faults_read);
	errno = 0;
	s->tx = ring_open(dir, port, peer, tag);
	if (s->tx)
		s->rx = ring_open(dir, peer, port, tag);
	int err = errno;
	s->stage = malloc(RDMANY_LINK_BURST_MAX);
	if (!s->tx || !s->rx || !s->stage) {
		lsim_close(&s->l);
		return err == EMFILE || err == ENFILE ? -err : -EIO;
	}
	s->rd = atomic_load(&s->rx->prod);      /* what was sent before this process listened is lost */
	atomic_store(&s->rx->cons, s->rd);
	lsim_rec_open(s, tag);
	lsim_stale_load(s, tag);
	atomic_store(&s->tx->writer_pid, (uint32_t)getpid());
	*out = &s->l;
	return 0;
}

/* Frames the link takes now: all of them, or with flow control what the receiver has room for. */
static uint64_t tx_room(struct lsim *s)
{
	if (!s->hwfc)
		return UINT64_MAX;
	uint64_t out = atomic_load_explicit(&s->tx->prod, memory_order_relaxed) - atomic_load_explicit(&s->tx->cons, memory_order_acquire);
	return out >= LSIM_SLOTS - 1 ? 0 : LSIM_SLOTS - 1 - out;
}

static void put_frames(struct lsim *s, const uint8_t *data, size_t len)
{
	if (s->mute && (!s->mute_until || lsim_now() < s->mute_until)) {
		s->st_muted += (len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;
		return;                 /* taken, and lost on the way */
	}
	uint64_t p = atomic_load_explicit(&s->tx->prod, memory_order_relaxed);
	uint64_t due = s->lag_ns ? lsim_now() + s->lag_ns : 0;
	while (len) {
		uint32_t n = len > RDMANY_LINK_FRAME ? RDMANY_LINK_FRAME : (uint32_t)len;
		memcpy(slot_of(s->tx, p), data, n);
		s->tx->len[p % LSIM_SLOTS] = n;
		s->tx->due[p % LSIM_SLOTS] = due;
		atomic_store_explicit(&s->tx->prod, ++p, memory_order_release);
		data += n;
		len -= n;
	}
}

static uint8_t *lsim_tx_get(struct rdmany_link_end *l, size_t *cap)
{
	struct lsim *s = (struct lsim *)l;
	if (s->staged)
		return NULL;
	s->staged = 1;
	*cap = RDMANY_LINK_BURST_MAX;
	return s->stage;
}

static int lsim_tx_put(struct rdmany_link_end *l, uint8_t *burst, size_t len)
{
	struct lsim *s = (struct lsim *)l;
	if (burst != s->stage || !s->staged || len > RDMANY_LINK_BURST_MAX)
		return -EIO;
	if (len && tx_room(s) < (len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME)
		return -EAGAIN;
	put_frames(s, burst, len);
	s->staged = 0;
	return 0;
}

static int lsim_tx_ctl(struct rdmany_link_end *l, const void *data, size_t len)
{
	struct lsim *s = (struct lsim *)l;
	if (!len || len > RDMANY_LINK_FRAME)
		return -EIO;
	if (!tx_room(s))
		return -EAGAIN;
	put_frames(s, data, len);
	return 0;
}

/* ---- zero copy, modelled ---- */

static int reg_find(struct lsim *s, int rx, const uint8_t *va, size_t len)
{
	for (int i = 0; i < LSIM_REGS; i++)
		if (s->reg[i].uses && s->reg[i].rx == rx && va >= s->reg[i].va && (size_t)(va - s->reg[i].va) <= s->reg[i].len &&
		    len <= s->reg[i].len - (size_t)(va - s->reg[i].va))
			return i;
	return -1;
}

static int lsim_mem_reg(struct rdmany_link_end *l, int rx, void *va, size_t len)
{
	struct lsim *s = (struct lsim *)l;
	int i = reg_find(s, rx, va, len);

	if (((uintptr_t)va | len) & (RDMANY_LINK_PAGE - 1) || !len)
		return -EINVAL;
	if (i >= 0) {
		s->reg[i].uses++;
		return 0;
	}
	for (i = 0; i < LSIM_REGS; i++) {
		if (s->reg[i].uses)
			continue;
		s->reg[i].va = va;
		s->reg[i].len = len;
		s->reg[i].rx = rx;
		s->reg[i].uses = 1;
		return 0;
	}
	return -ENOSPC;
}

static int lsim_mem_unreg(struct rdmany_link_end *l, int rx, void *va, size_t len)
{
	struct lsim *s = (struct lsim *)l;
	int i = reg_find(s, rx, va, len);

	if (i < 0)
		return -ENOENT;
	if (--s->reg[i].uses == 0 && rx && s->place_n && s->place_va >= s->reg[i].va && s->place_va < s->reg[i].va + s->reg[i].len)
		s->place_n = 0;
	return 0;
}

static ssize_t lsim_tx_raw(struct rdmany_link_end *l, const uint8_t *src, size_t len, uint64_t *mark)
{
	struct lsim *s = (struct lsim *)l;
	uint64_t room = tx_room(s), frames = (len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;

	if (reg_find(s, 0, src, len) < 0)
		return -ENOENT;
	if (room > 64)
		room = 64;                      /* in pieces, as a ring of descriptors takes them */
	if (!room)
		return 0;
	if (frames > room)
		len = (size_t)room * RDMANY_LINK_FRAME;
	put_frames(s, src, len);
	*mark = atomic_load_explicit(&s->tx->prod, memory_order_relaxed);
	return (ssize_t)len;
}

static int lsim_tx_done(struct rdmany_link_end *l, uint64_t mark)
{
	struct lsim *s = (struct lsim *)l;
	/* with flow control a frame has "left" once the receiver took it, which keeps the caller waiting as on a cable */
	return !s->hwfc || atomic_load_explicit(&s->tx->cons, memory_order_acquire) >= mark;
}

static void lsim_rx_place(struct rdmany_link_end *l, uint8_t *va, uint32_t n)
{
	struct lsim *s = (struct lsim *)l;

	s->place_n = 0;
	if (!va || !n || reg_find(s, 1, va, (size_t)n * RDMANY_LINK_FRAME) < 0)
		return;
	s->place_va = va;
	s->place_first = s->rd;
	s->place_steer = s->rd + s->posted;     /* the frames before this one already have their buffer */
	s->place_n = n;
}

static int lsim_rx_next(struct rdmany_link_end *l, const uint8_t **data, uint32_t *len)
{
	struct lsim *s = (struct lsim *)l;
	uint64_t p;
again:
	if (__builtin_expect(atomic_load_explicit(&g_tbs_arm_gen, memory_order_relaxed) != s->arm_gen, 0))
		lsim_stale_armed(s);
	p = atomic_load_explicit(&s->rx->prod, memory_order_acquire);
	if (s->stale_i < s->stale_n && atomic_load_explicit(&g_tbs_rx_total, memory_order_relaxed) >= s->stale_after) {
		/* RDMANY_SIM_STALE: at the first poll, or between two units (the lane idle for a while) */
		uint64_t now = lsim_now();
		if (p != s->rd)
			s->idle_since = 0;
		else if (!s->idle_since)
			s->idle_since = now;
		if (!s->stale_after || (p == s->rd && now - s->idle_since >= LSIM_STALE_IDLE)) {
			*data = s->stale + (size_t)s->stale_i * RDMANY_LINK_FRAME;
			*len = s->stale_len[s->stale_i++];
			return 1;
		}
	}
	if (p == s->rd)
		return 0;
	if (p - s->rd > LSIM_SLOTS) {
		fprintf(stderr, "rdmany: simulated link %s: %llu frames arrived unread in a ring of %u: frames overwritten\n",
			l->spec, (unsigned long long)(p - s->rd), LSIM_SLOTS);
		return -EIO;
	}
	uint64_t due = s->rx->due[s->rd % LSIM_SLOTS];
	if (due && lsim_now() < due)
		return 0;                       /* on its way still (RDMANY_SIM_LAG at the sender) */
	*data = slot_of(s->rx, s->rd);
	*len = s->rx->len[s->rd % LSIM_SLOTS];
	if (g_tbs_drop.on || g_tbs_damage.on) {
		/* the faults of the tests (RDMANY_SIM_DROP, RDMANY_SIM_DAMAGE): the frame's place is taken either way */
		int drop = tbf_hit(&g_tbs_drop, *data, *len), bad = !drop && tbf_hit(&g_tbs_damage, *data, *len);
		if (drop || bad) {
			s->rd++;
			if (s->place_n && s->rd - s->place_first >= s->place_n)
				s->place_n = 0;
			atomic_store_explicit(&s->rx->cons, s->rd, memory_order_release);
			if (drop)
				goto again;
			return -EBADMSG;
		}
	}
	if (s->place_n && s->rd >= s->place_steer && s->rd - s->place_first < s->place_n) {
		/* a frame steered into the caller's memory */
		uint8_t *dst = s->place_va + (size_t)(s->rd - s->place_first) * RDMANY_LINK_FRAME;
		memcpy(dst, *data, *len);
		*data = dst;
	}
	lsim_rec_put(s, *data, *len);
	atomic_fetch_add_explicit(&g_tbs_rx_total, 1, memory_order_relaxed);
	s->rd++;
	if (s->place_n && s->rd - s->place_first >= s->place_n)
		s->place_n = 0;
	atomic_store_explicit(&s->rx->cons, s->rd, memory_order_release);
	return 1;
}

static int lsim_peer_gone(struct rdmany_link_end *l)
{
	struct lsim *s = (struct lsim *)l;
	uint32_t pid = atomic_load(&s->rx->writer_pid);
	if (!pid)
		return 0;                       /* never opened, or closed in order: the backend's BYE tells */
	if (kill((pid_t)pid, 0) && errno != EPERM)
		return 1;
	/* a process that exited and was not reaped yet is gone too */
	char path[64], state = 0;
	snprintf(path, sizeof(path), "/proc/%u/stat", pid);
	FILE *f = fopen(path, "r");
	if (f) {
		if (fscanf(f, "%*d (%*[^)]) %c", &state) != 1)
			state = 0;
		fclose(f);
	}
	return state == 'Z' || state == 'X';
}

const struct rdmany_link_ops rdmany_link_sim = {
	.name = "sim",
	.enumerate = lsim_enumerate,
	.open = lsim_open,
	.close = lsim_close,
	.tx_get = lsim_tx_get,
	.tx_put = lsim_tx_put,
	.tx_ctl = lsim_tx_ctl,
	.rx_next = lsim_rx_next,
	.peer_gone = lsim_peer_gone,
	.mem_reg = lsim_mem_reg,
	.mem_unreg = lsim_mem_unreg,
	.tx_raw = lsim_tx_raw,
	.tx_done = lsim_tx_done,
	.rx_place = lsim_rx_place,
};
