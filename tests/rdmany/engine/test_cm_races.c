// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * test_cm_races - the connection manager's destroy against another thread's GET_EVENT, many times, for
 * ThreadSanitizer (`make races` builds it with -fsanitize=thread over the manager and the library's sources, and runs
 * it with halt_on_error: any report fails it). One process, one port of the simulation, no peer.
 *
 * Each round: an identifier resolves a multicast address, which queues its ADDR_RESOLVED at once (the one active
 * device: a join is local) and makes the channel readable; a taker thread polls the channel and asks for the event
 * (GET_EVENT, blocking channel); the main thread destroys the identifier at the same moment, after a spin of a few
 * microseconds that changes from round to round. Every hundredth round the taker stays away, so that the destroy
 * waits its bound and drops the event while the taker polls again in the next round. A round must end in one of two
 * ways:
 *   - the taker got the event, and the destroy reported it (events_reported 1);
 *   - the destroy dropped it with its byte: reported 0, the descriptor not readable, the taker not in GET_EVENT.
 * A taker left in GET_EVENT is the hang of rping's client (scenario cm-destroy-signalled of test_verbs), and any data
 * race between the destroy's wait for a signalled event (rcm.c, destroy_grace) and the GET_EVENT that takes it is
 * ThreadSanitizer's report. The rounds whose event is taken must also average well under the bound: GET_EVENT wakes
 * the waiting destroy.
 *
 * Then a stream: a second thread joins one multicast group after another on an identifier (each join queues its
 * MULTICAST_JOIN event at once, about one a millisecond) while the main thread destroys it, with nobody taking any
 * event. The destroy's deadline is fixed when it begins: it must return within the bound plus some slack, not wait
 * while the stream lasts (the second reading's M1: a listener destroyed under incoming requests waited 1.9 s).
 *
 * The grace is turned on (RDMANY_CM_DESTROY_GRACE=1, the default on macOS only) with a bound of 100 ms
 * (RCM_TEST_DESTROY_GRACE_US: built with RDMANY_TESTING).
 *   RCM_RACES_ROUNDS   rounds (default 3000)
 *   RDMANY_TEST_DIR   where the simulated fabric goes (default /dev/shm, else /tmp); removed at the end
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <infiniband/verbs.h>

#include "rcm.h"
#include "rcm_abi.h"

/* The line formatted in b (cap bytes; n, the length it would have had, may pass cap), ended by its newline and written
 * with one write(2) to fd, so that what other threads or processes write meanwhile lands before it or after it, never
 * inside (a runner looks for a text on a whole line); a line longer than the buffer is cut, and ends in " [line cut]".
 * errno kept. */
#define FLINE_MAX 16384

static void fline_put(int fd, char *b, size_t cap, size_t n)
{
	static const char cut[] = " [line cut]\n";
	const char *p = b;
	int e = errno;

	if (n < cap) {
		b[n++] = '\n';
	} else {
		memcpy(b + cap - (sizeof(cut) - 1), cut, sizeof(cut) - 1);
		n = cap;
	}
	while (n > 0) {
		ssize_t w = write(fd, p, n);

		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			break;
		p += w;
		n -= (size_t)w;
	}
	errno = e;
}

/* a line of one format, its prefix a literal in it */
static void __attribute__((format(printf, 1, 2))) fline_say(const char *fmt, ...)
{
	char b[FLINE_MAX];
	va_list ap;
	int k;

	va_start(ap, fmt);
	k = vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	fline_put(fileno(stderr), b, sizeof(b), k > 0 ? (size_t)k : 0);
}

/* a failure: its line, "test_cm_races: FAIL: " and the message, written whole; then the end */
#define FAIL(...) do { fline_say("test_cm_races: FAIL: " __VA_ARGS__); exit(1); } while (0)

static int g_fd;
static atomic_uint g_round;		/* the round the main thread started */
static atomic_uint g_done;		/* the last round the taker finished */
static atomic_int g_in_get;		/* the taker is in GET_EVENT */
static atomic_uint g_taken;		/* events the taker got */
static atomic_int g_stop;
static atomic_uint g_stream_id;		/* the identifier the streamer joins groups on (0: none yet) */
static atomic_int g_stream_stop;
static atomic_uint g_joins;

#define BOUND_MS 100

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

static void cmd(void *c, size_t len, uint32_t op, const char *what)
{
	struct rcm_hdr *h = c;

	h->cmd = op;
	h->in = (uint16_t)(len - sizeof(*h));
	if (rdmany_ucma_write(g_fd, c, len) != (ssize_t)len)
		FAIL("%s: %s", what, strerror(errno));
}

static void *taker(void *arg)
{
	unsigned int last = 0;

	(void)arg;
	while (!atomic_load(&g_stop)) {
		unsigned int r = atomic_load(&g_round);
		struct pollfd p = { .fd = g_fd, .events = POLLIN };

		if (r == last) {
			sched_yield();
			continue;
		}
		if (!(r % 100)) {	/* away this round: nobody takes its event */
			last = r;
			atomic_store(&g_done, r);
			continue;
		}
		/* the round's event, if it comes: the destroy may have dropped it before this poll */
		if (poll(&p, 1, 20) == 1) {
			struct rcm_event_resp ev;
			struct rcm_get_event g = { 0 };

			memset(&ev, 0, sizeof(ev));
			g.response = (uintptr_t)&ev;
			g.out = sizeof(ev);
			atomic_store(&g_in_get, 1);
			cmd(&g, sizeof(g), RCM_CMD_GET_EVENT, "GET_EVENT");
			atomic_store(&g_in_get, 0);
			if (ev.event != RCM_EV_ADDR_RESOLVED)
				FAIL("round %u: event %u, not ADDR_RESOLVED", r, ev.event);
			atomic_fetch_add(&g_taken, 1);
		}
		last = r;
		atomic_store(&g_done, r);
	}
	return NULL;
}

/* joins one group after another on g_stream_id, about one a millisecond, until a join fails (the identifier went),
 * or for 2 s at most (so that a destroy whose deadline moves with the stream ends, and is seen to take that long) */
static void *streamer(void *arg)
{
	unsigned int id, k = 0;
	uint64_t end;

	(void)arg;
	while (!(id = atomic_load(&g_stream_id)))
		sched_yield();
	end = now_ms() + 2000;
	while (!atomic_load(&g_stream_stop) && now_ms() < end) {
		struct rcm_join_ip_mcast j = { 0 };
		struct rcm_create_id_resp r = { 0 };
		struct sockaddr_in *a = (struct sockaddr_in *)&j.addr;
		struct timespec t = { 0, 1000000 };

		j.id = id;
		j.uid = ++k;
		j.response = (uintptr_t)&r;
		j.out = sizeof(r);
		a->sin_family = AF_INET;
		a->sin_addr.s_addr = htonl(0xef020000u + k);	/* 239.2.x.y */
		j.cmd = RCM_CMD_JOIN_IP_MCAST;
		j.in = sizeof(j) - sizeof(struct rcm_hdr);
		if (rdmany_ucma_write(g_fd, &j, sizeof(j)) != (ssize_t)sizeof(j))
			break;		/* the identifier is gone */
		atomic_fetch_add(&g_joins, 1);
		nanosleep(&t, NULL);
	}
	return NULL;
}

static int rm_tree(const char *d)
{
	char c[600];

	snprintf(c, sizeof(c), "rm -rf '%s'", d);
	return system(c);
}

int main(void)
{
	const char *base = getenv("RDMANY_TEST_DIR"), *v = getenv("RCM_RACES_ROUNDS");
	unsigned int rounds = v && *v ? (unsigned int)strtoul(v, NULL, 0) : 3000, reported_sum = 0, dropped = 0;
	uint64_t t0, t_taken_us;
	char dir[512], sim[600];
	pthread_t th;

	if (!base || !*base)
		base = access("/dev/shm", W_OK) ? "/tmp" : "/dev/shm";
	snprintf(dir, sizeof(dir), "%s/test-cm-races-%d", base, (int)getpid());
	rm_tree(dir);
	if (mkdir(dir, 0700))
		FAIL("mkdir %s: %s", dir, strerror(errno));
	snprintf(sim, sizeof(sim), "%s:1", dir);
	setenv("RDMANY_SIM", sim, 1);
	setenv("RDMANY_SIM_GROUP", "1", 1);
	setenv("RDMANY_BACKEND", "shm", 1);
	setenv("RDMANY_CM_DESTROY_GRACE", "1", 1);
	setenv("RCM_TEST_DESTROY_GRACE_US", "100000", 1);
	unsetenv("RDMANY_CM_DEVICES");
	g_fd = rdmany_ucma_open();
	if (g_fd < 0)
		FAIL("an event channel: %s", strerror(errno));
	if (pthread_create(&th, NULL, taker, NULL))
		FAIL("thread");
	t_taken_us = 0;
	for (unsigned int r = 1; r <= rounds; r++) {
		struct rcm_create_id c = { 0 };
		struct rcm_create_id_resp cr = { 0 };
		struct rcm_resolve_ip ri = { 0 };
		struct rcm_destroy_id d = { 0 };
		struct rcm_destroy_id_resp dr = { 0 };
		struct sockaddr_in *dst = (struct sockaddr_in *)&ri.dst_addr;
		struct pollfd p = { .fd = g_fd, .events = POLLIN };
		uint64_t end;

		c.uid = r;
		c.response = (uintptr_t)&cr;
		c.out = sizeof(cr);
		c.ps = RCM_PS_UDP;
		c.qp_type = IBV_QPT_UD;
		cmd(&c, sizeof(c), RCM_CMD_CREATE_ID, "CREATE_ID");
		atomic_store(&g_round, r);
		dst->sin_family = AF_INET;
		dst->sin_addr.s_addr = htonl(0xef010101);	/* 239.1.1.1 */
		ri.id = cr.id;
		ri.timeout_ms = 1000;
		cmd(&ri, sizeof(ri), RCM_CMD_RESOLVE_IP, "RESOLVE_IP");	/* ADDR_RESOLVED queued, the channel readable */
		for (volatile unsigned int k = 0; k < (r * 2654435761u) % 4000; k++)
			;
		d.id = cr.id;
		d.response = (uintptr_t)&dr;
		d.out = sizeof(dr);
		t0 = now_us();
		cmd(&d, sizeof(d), RCM_CMD_DESTROY_ID, "DESTROY_ID");
		if (dr.events_reported)
			t_taken_us += now_us() - t0;
		if (dr.events_reported > 1 || (!(r % 100) && dr.events_reported))
			FAIL("round %u: the destroy reported %u events, not %s", r, dr.events_reported,
			     r % 100 ? "0 or 1" : "0 (nobody took it)");
		reported_sum += dr.events_reported;
		dropped += !dr.events_reported;
		/* the round's end: the taker done with it, and not left waiting in GET_EVENT */
		end = now_ms() + 2000;
		while (atomic_load(&g_done) != r) {
			if (now_ms() > end)
				FAIL("round %u: the taker %s 2 s after the destroy (events reported %u)", r,
				     atomic_load(&g_in_get) ? "still waits in GET_EVENT" : "has not finished the round",
				     dr.events_reported);
			sched_yield();
		}
		if (atomic_load(&g_taken) != reported_sum)
			FAIL("round %u: the taker got %u events, the destroys reported %u", r, atomic_load(&g_taken),
			     reported_sum);
		if (poll(&p, 1, 0) != 0)
			FAIL("round %u: the descriptor stays readable after the round", r);
	}
	atomic_store(&g_stop, 1);
	pthread_join(th, NULL);
	if (reported_sum && t_taken_us / reported_sum > BOUND_MS * 1000 / 4)
		FAIL("a destroy whose event was taken took %llu us on average: it waited for its bound (%d ms) instead of "
		     "ending when the event was taken", (unsigned long long)(t_taken_us / reported_sum), BOUND_MS);

	/* the stream */
	{
		struct rcm_create_id c = { 0 };
		struct rcm_create_id_resp cr = { 0 };
		struct rcm_resolve_ip ri = { 0 };
		struct rcm_destroy_id d = { 0 };
		struct rcm_destroy_id_resp dr = { 0 };
		struct sockaddr_in *dst = (struct sockaddr_in *)&ri.dst_addr;
		struct timespec t = { 0, 30000000 };
		pthread_t st;
		uint64_t dt;

		if (pthread_create(&st, NULL, streamer, NULL))
			FAIL("thread");
		c.uid = 999999;
		c.response = (uintptr_t)&cr;
		c.out = sizeof(cr);
		c.ps = RCM_PS_UDP;
		c.qp_type = IBV_QPT_UD;
		cmd(&c, sizeof(c), RCM_CMD_CREATE_ID, "CREATE_ID");
		dst->sin_family = AF_INET;
		dst->sin_addr.s_addr = htonl(0xef010101);
		ri.id = cr.id;
		ri.timeout_ms = 1000;
		cmd(&ri, sizeof(ri), RCM_CMD_RESOLVE_IP, "RESOLVE_IP");	/* a device for the joins */
		atomic_store(&g_stream_id, cr.id);
		nanosleep(&t, NULL);	/* the stream under way */
		d.id = cr.id;
		d.response = (uintptr_t)&dr;
		d.out = sizeof(dr);
		t0 = now_us();
		cmd(&d, sizeof(d), RCM_CMD_DESTROY_ID, "DESTROY_ID");
		dt = now_us() - t0;
		atomic_store(&g_stream_stop, 1);
		pthread_join(st, NULL);
		if (dr.events_reported)
			FAIL("the stream's destroy reported %u events: nobody took any", dr.events_reported);
		if (dt > (BOUND_MS + 100) * 1000)
			FAIL("the destroy took %llu ms while events kept coming (%u joins): its deadline moved with them",
			     (unsigned long long)(dt / 1000), atomic_load(&g_joins));
		printf("test_cm_races: the destroy under a stream of %u joins took %llu us\n", atomic_load(&g_joins),
		       (unsigned long long)dt);
	}
	rdmany_ucma_close(g_fd);
	rm_tree(dir);
	printf("test_cm_races: %u rounds, %u events taken during the destroy (%llu us on average), %u dropped: ok\n",
	       rounds, reported_sum, (unsigned long long)(reported_sum ? t_taken_us / reported_sum : 0), dropped);
	return 0;
}
