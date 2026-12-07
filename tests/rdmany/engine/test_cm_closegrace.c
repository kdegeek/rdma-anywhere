// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * test_cm_closegrace - a destroy waiting in its grace while another thread closes the event channel (from the second
 * reading's probe, round 2, of the destroy's grace). Closing a channel while one of its identifiers is being
 * destroyed is an application bug (rdma_destroy_event_channel(3)). The kernel's ucma lets the destroy finish: its
 * write() holds the file, whose release (ucma_close) runs when it returns. So does this manager (rcm.c,
 * rdmany_ucma_close: a channel with a command under way ends with its last command): the destroy succeeds, and the
 * channel and its identifiers end after it, touching nothing freed. `make cmfuzz` builds it with AddressSanitizer and
 * UBSan over the manager and the library's sources, and with RDMANY_TESTING for a bound of 200 ms; any report fails
 * it. Before the channel's end waited for its commands, the close freed the identifier under the destroy (a heap
 * use-after-free without destroy_grace's re-check, EINVAL with it).
 *
 * One process, one port of the simulation, no peer: an identifier resolves a multicast address (its ADDR_RESOLVED
 * queued at once, nobody takes it), a second thread closes the channel 20 ms later, and the destroy, waiting in its
 * grace, must succeed (no event reported) at about its bound.
 *   RDMANY_TEST_DIR   where the simulated fabric goes (default /dev/shm, else /tmp); removed at the end
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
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

/* a failure: its line, "test_cm_closegrace: FAIL: " and the message, written whole; then the end */
#define FAIL(...) do { fline_say("test_cm_closegrace: FAIL: " __VA_ARGS__); exit(1); } while (0)

static int g_fd;
static int g_closed;

static uint64_t now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

static void *closer(void *arg)
{
	struct timespec t = { 0, 20000000 };

	(void)arg;
	nanosleep(&t, NULL);
	g_closed = rdmany_ucma_close(g_fd);
	return NULL;
}

int main(void)
{
	const char *base = getenv("RDMANY_TEST_DIR");
	char dir[512], sim[600];
	struct rcm_create_id c = { 0 };
	struct rcm_create_id_resp cr = { 0 };
	struct rcm_resolve_ip ri = { 0 };
	struct rcm_destroy_id d = { 0 };
	struct rcm_destroy_id_resp dr = { 0 };
	struct sockaddr_in *dst = (struct sockaddr_in *)&ri.dst_addr;
	pthread_t th;
	uint64_t t0, dt;
	ssize_t n;
	int err;

	if (!base || !*base)
		base = access("/dev/shm", W_OK) ? "/tmp" : "/dev/shm";
	snprintf(dir, sizeof(dir), "%s/test-cm-closegrace-%d", base, (int)getpid());
	if (mkdir(dir, 0700))
		FAIL("mkdir %s: %s", dir, strerror(errno));
	snprintf(sim, sizeof(sim), "%s:1", dir);
	setenv("RDMANY_SIM", sim, 1);
	setenv("RDMANY_SIM_GROUP", "1", 1);
	setenv("RDMANY_BACKEND", "shm", 1);
	setenv("RDMANY_CM_DESTROY_GRACE", "1", 1);
	setenv("RCM_TEST_DESTROY_GRACE_US", "200000", 1);
	unsetenv("RDMANY_CM_DEVICES");
	g_fd = rdmany_ucma_open();
	if (g_fd < 0)
		FAIL("an event channel: %s", strerror(errno));
	c.uid = 1;
	c.response = (uintptr_t)&cr;
	c.out = sizeof(cr);
	c.ps = RCM_PS_UDP;
	c.qp_type = IBV_QPT_UD;
	c.cmd = RCM_CMD_CREATE_ID;
	c.in = sizeof(c) - sizeof(struct rcm_hdr);
	if (rdmany_ucma_write(g_fd, &c, sizeof(c)) != (ssize_t)sizeof(c))
		FAIL("CREATE_ID: %s", strerror(errno));
	dst->sin_family = AF_INET;
	dst->sin_addr.s_addr = htonl(0xef010101);	/* 239.1.1.1: ADDR_RESOLVED at once */
	ri.id = cr.id;
	ri.timeout_ms = 1000;
	ri.cmd = RCM_CMD_RESOLVE_IP;
	ri.in = sizeof(ri) - sizeof(struct rcm_hdr);
	if (rdmany_ucma_write(g_fd, &ri, sizeof(ri)) != (ssize_t)sizeof(ri))
		FAIL("RESOLVE_IP: %s", strerror(errno));
	if (pthread_create(&th, NULL, closer, NULL))
		FAIL("thread");
	d.id = cr.id;
	d.response = (uintptr_t)&dr;
	d.out = sizeof(dr);
	d.cmd = RCM_CMD_DESTROY_ID;
	d.in = sizeof(d) - sizeof(struct rcm_hdr);
	t0 = now_us();
	n = rdmany_ucma_write(g_fd, &d, sizeof(d));
	err = errno;
	dt = now_us() - t0;
	pthread_join(th, NULL);
	snprintf(sim, sizeof(sim), "rm -rf '%s'", dir);
	if (system(sim))
		fprintf(stderr, "test_cm_closegrace: %s not removed\n", dir);
	if (g_closed)
		FAIL("the channel's close returned %d", g_closed);
	if (n != (ssize_t)sizeof(d))
		FAIL("the destroy whose channel was closed during its grace returned %zd (%s): the kernel's manager lets it "
		     "finish", n, n < 0 ? strerror(err) : "a short write");
	if (dr.events_reported)
		FAIL("the destroy reported %u events: nobody took any", dr.events_reported);
	if (dt >= 1000000)
		FAIL("the destroy took %llu ms (the bound is 200 ms here)", (unsigned long long)(dt / 1000));
	printf("test_cm_closegrace: the destroy finished after %llu us, its channel closed under it: ok\n",
	       (unsigned long long)dt);
	return 0;
}
