// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * test_cm_fuzz - the connection manager (rdmany/cm) under random frames, for a bounded time, built with
 * AddressSanitizer and UBSan (rdmany/engine/Makefile: make cmfuzz; part of make check). The protection review's F5.
 *
 * One process, on the engine's simulation (one port, no peer): the manager in it, and this program as its peer.
 *   - Passive side: connections to the manager's listener carry random frames: random headers, frames of this
 *     protocol of every type and length, HELLOs with random tags and counts, random cuts and abrupt ends.
 *   - Active side: the manager resolves and connects to a listener of this program's, which answers with random
 *     CHALLENGEs, HELLO_REPLYs, REPs and the rest.
 * At the end the listener must still answer a holder of the key, with a proof that holds. Any memory fault or
 * undefined behaviour stops the program (halt_on_error); exit 0 otherwise.
 *
 *   RDMANY_TEST_FUZZ_S   seconds of fuzzing (default 12; half on each side)
 *   RDMANY_TEST_FUZZ_SEED   the random seed (default: from the time; printed)
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <infiniband/verbs.h>

#include "rcm.h"
#include "rcm_abi.h"
#include "rcm_wire.h"

static uint64_t g_rng;

static uint32_t rnd(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return (uint32_t)(g_rng >> 11);
}

static uint64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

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

/* a failure: its line, "test_cm_fuzz: " and the message, written whole; then the end */
#define DIE(...) do { fline_say("test_cm_fuzz: " __VA_ARGS__); exit(1); } while (0)

static int g_ch;		/* the manager's event channel */

static int cmd(void *c, size_t len, uint32_t op)
{
	struct rcm_hdr *h = c;

	h->cmd = op;
	h->in = (uint16_t)(len - sizeof(*h));
	return rdmany_ucma_write(g_ch, c, len) == (ssize_t)len ? 0 : errno;
}

static uint32_t create_id(void)
{
	struct rcm_create_id c = { 0 };
	struct rcm_create_id_resp r = { 0 };

	c.uid = 1;
	c.response = (uintptr_t)&r;
	c.out = sizeof(r);
	c.ps = RCM_PS_TCP;
	c.qp_type = IBV_QPT_RC;
	if (cmd(&c, sizeof(c), RCM_CMD_CREATE_ID))
		DIE("CREATE_ID: %s", strerror(errno));
	return r.id;
}

static void addr(struct sockaddr_in6 *a6, int port)
{
	struct sockaddr_in *a = (struct sockaddr_in *)a6;

	memset(a6, 0, sizeof(*a6));
	a->sin_family = AF_INET;
	a->sin_port = htons((uint16_t)port);
	inet_pton(AF_INET, "127.0.0.1", &a->sin_addr);
}

/* every waiting event taken (the channel is non-blocking) */
static void drain(void)
{
	struct rcm_get_event g = { 0 };
	struct rcm_event_resp ev;

	g.response = (uintptr_t)&ev;
	g.out = sizeof(ev);
	while (!cmd(&g, sizeof(g), RCM_CMD_GET_EVENT))
		;
}

static void destroy(uint32_t id)
{
	struct rcm_destroy_id d = { 0 };
	struct rcm_destroy_id_resp r;

	d.id = id;
	d.response = (uintptr_t)&r;
	d.out = sizeof(r);
	cmd(&d, sizeof(d), RCM_CMD_DESTROY_ID);
}

static int raw_connect(int port)
{
	struct sockaddr_in6 a6;
	int s = socket(AF_INET, SOCK_STREAM, 0);

	addr(&a6, port);
	if (s < 0 || connect(s, (struct sockaddr *)&a6, sizeof(struct sockaddr_in))) {
		if (s >= 0)
			close(s);
		return -1;
	}
	fcntl(s, F_SETFL, O_NONBLOCK);
	return s;
}

static void drop_input(int s)
{
	char b[2048];

	while (read(s, b, sizeof(b)) > 0)
		;
}

/* one random frame, written in random pieces */
static void random_frame(int s)
{
	uint8_t f[RCM_FRAME_HDR + 1200];
	uint32_t len = rnd() % 4 ? rnd() % 300 : rnd() % 1200, type, total;

	for (size_t i = 0; i < sizeof(f); i++)
		f[i] = (uint8_t)rnd();
	switch (rnd() % 4) {
	case 0:		/* random bytes */
		total = rnd() % 64;
		break;
	case 1:		/* a header of this protocol, a type of any value, a length of any value */
		rcm_frame(f, (uint8_t)rnd(), len);
		if (rnd() % 3 == 0)
			f[4] = (uint8_t)(rnd() % 4);	/* another version */
		total = RCM_FRAME_HDR + (rnd() % 2 ? len : rnd() % (len + 1));
		break;
	default:	/* a known type, a length within the limit: a payload that is parsed */
		type = 1 + rnd() % RCM_MSG_LAST;
		len %= RCM_PAYLOAD_MAX + 1;
		rcm_frame(f, (uint8_t)type, len);
		if (type == RCM_MSG_HELLO && len > 24)
			f[RCM_FRAME_HDR + 24] = (uint8_t)(rnd() % 12);	/* the count of cables, often in range */
		total = RCM_FRAME_HDR + len;
		break;
	}
	for (uint32_t at = 0; at < total;) {
		uint32_t k = 1 + rnd() % (total - at);
		ssize_t w = write(s, f + at, k);

		if (w <= 0)
			return;
		at += (uint32_t)w;
	}
}

static void passive_round(int port)
{
	int s = raw_connect(port + RCM_PORT_OFFSET), frames = (int)(rnd() % 6);

	if (s < 0)
		return;
	usleep(rnd() % 3000);
	drop_input(s);
	for (int i = 0; i < frames; i++)
		random_frame(s);
	if (rnd() % 2)
		shutdown(s, SHUT_WR);
	usleep(rnd() % 2000);
	drop_input(s);
	close(s);
}

/* the manager connects to this program's listener, which answers at random */
static void active_round(int lfd, int port)
{
	uint32_t id = create_id();
	struct rcm_resolve_ip r = { 0 };
	uint64_t end = now_ms() + 300;

	addr(&r.dst_addr, port);
	r.id = id;
	r.timeout_ms = 200;
	cmd(&r, sizeof(r), RCM_CMD_RESOLVE_IP);
	while (now_ms() < end) {
		struct pollfd q = { .fd = lfd, .events = POLLIN };
		int c;

		if (poll(&q, 1, 20) == 1 && (c = accept(lfd, NULL, NULL)) >= 0) {
			fcntl(c, F_SETFL, O_NONBLOCK);
			if (rnd() % 2) {
				uint8_t ns[RCM_NONCE];

				for (int i = 0; i < RCM_NONCE; i++)
					ns[i] = (uint8_t)rnd();
				uint8_t f[RCM_FRAME_HDR + RCM_NONCE];

				rcm_frame(f, RCM_MSG_CHALLENGE, RCM_NONCE);
				memcpy(f + RCM_FRAME_HDR, ns, RCM_NONCE);
				if (write(c, f, sizeof(f)) < 0) {
					/* the manager went: nothing to do */
				}
			}
			usleep(2000);
			drop_input(c);
			for (int i = rnd() % 4; i > 0; i--)
				random_frame(c);
			usleep(rnd() % 3000);
			close(c);
		}
		drain();
		{
			/* sometimes a route and a connection, whatever state the identifier is in */
			struct rcm_resolve_route rr = { 0 };
			struct rcm_connect cc = { 0 };

			rr.id = id;
			cmd(&rr, sizeof(rr), RCM_CMD_RESOLVE_ROUTE);
			cc.id = id;
			cc.conn_param.qp_num = 0x123;
			cc.conn_param.valid = 1;
			cmd(&cc, sizeof(cc), RCM_CMD_CONNECT);
		}
	}
	drain();
	destroy(id);
}

/* a holder of the key: the listener must answer with a proof that holds */
static void final_check(int port, const char *key)
{
	uint8_t p[RCM_PAYLOAD_MAX + RCM_FRAME_HDR], ns[RCM_NONCE], nc[RCM_NONCE] = { 7 }, tag[RCM_TAG], proof[RCM_TAG];
	uint8_t hello[64], f[RCM_FRAME_HDR + 64];
	struct rcm_buf b = { hello, 0, sizeof(hello), 0 };
	size_t got = 0;
	uint8_t type;
	uint32_t len;
	int s = raw_connect(port + RCM_PORT_OFFSET);
	uint64_t end = now_ms() + 3000;

	if (s < 0)
		DIE("the listener no longer takes connections");
	while (got < RCM_FRAME_HDR + RCM_NONCE && now_ms() < end) {
		ssize_t k = read(s, p + got, RCM_FRAME_HDR + RCM_NONCE - got);

		if (k > 0)
			got += (size_t)k;
		else
			usleep(1000);
	}
	if (got < RCM_FRAME_HDR + RCM_NONCE || rcm_unframe(p, &type, &len) || type != RCM_MSG_CHALLENGE)
		DIE("no CHALLENGE at the end");
	memcpy(ns, p + RCM_FRAME_HDR, RCM_NONCE);
	rcm_hello_tag(key, ns, nc, 2, RCM_PS_TCP, (uint16_t)port, tag);
	rcm_put16(&b, RCM_PS_TCP);
	rcm_put16(&b, (uint16_t)port);
	rcm_put32(&b, 0);
	rcm_put(&b, nc, RCM_NONCE);
	rcm_put8(&b, 1);
	rcm_put(&b, tag, RCM_TAG);
	rcm_put8(&b, 2);
	rcm_put8(&b, 0);
	rcm_frame(f, RCM_MSG_HELLO, (uint32_t)b.len);
	memcpy(f + RCM_FRAME_HDR, hello, b.len);
	if (write(s, f, RCM_FRAME_HDR + b.len) != (ssize_t)(RCM_FRAME_HDR + b.len))
		DIE("write");
	for (got = 0; got < RCM_FRAME_HDR + RCM_REPLY_LEN && now_ms() < end;) {
		ssize_t k = read(s, p + got, RCM_FRAME_HDR + RCM_REPLY_LEN - got);

		if (k > 0)
			got += (size_t)k;
		else if (k == 0)
			break;
		else
			usleep(1000);
	}
	if (got < RCM_FRAME_HDR + RCM_REPLY_LEN || rcm_unframe(p, &type, &len) || type != RCM_MSG_HELLO_REPLY)
		DIE("no answer to a holder of the key at the end");
	rcm_reply_proof(key, ns, nc, p[RCM_FRAME_HDR + 2], p[RCM_FRAME_HDR + 1], proof);
	if (p[RCM_FRAME_HDR] || !rcm_equal(proof, p + RCM_FRAME_HDR + 7, RCM_TAG))
		DIE("the answer at the end does not hold");
	close(s);
}

int main(void)
{
	const char *v;
	char dir[] = "/tmp/cm-fuzz-XXXXXX", sim[600], key[64], cmdline[700];
	unsigned int seconds = (v = getenv("RDMANY_TEST_FUZZ_S")) && *v ? (unsigned int)strtoul(v, NULL, 0) : 12;
	uint64_t seed = (v = getenv("RDMANY_TEST_FUZZ_SEED")) && *v ? strtoull(v, NULL, 0) : (uint64_t)time(NULL);
	unsigned long rounds_p = 0, rounds_a = 0;
	int port, aport, lfd, one = 1;
	struct sockaddr_in6 a6;

	signal(SIGPIPE, SIG_IGN);
	g_rng = seed * 2654435761u + 1;
	if (!mkdtemp(dir))
		DIE("mkdtemp");
	snprintf(sim, sizeof(sim), "%s:1", dir);
	setenv("RDMANY_SIM", sim, 1);
	setenv("RDMANY_SIM_GROUP", "1", 1);
	setenv("RDMANY_BACKEND", "shm", 1);
	setenv("RDMANY_CM_LISTEN", "127.0.0.1", 1);
	setenv("RDMANY_CM_TIMEOUT_MS", "300", 1);
	/* manager ports whose TCP ports (+ RCM_PORT_OFFSET) stay below Linux's ephemeral range (32768 up), so that no
	 * other connection of the host holds one; a port still taken (another listener) is drawn again below */
	port = 20000 + (int)(rnd() % 2700);
	aport = port + 1;
	g_ch = rdmany_ucma_open();
	if (g_ch < 0)
		DIE("no event channel: %s", strerror(errno));
	fcntl(g_ch, F_SETFL, O_NONBLOCK);
	{
		struct ibv_device **list = ibv_get_device_list(NULL);
		struct ibv_context *ctx = list ? ibv_open_device(list[0]) : NULL;
		union ibv_gid g;

		if (!ctx || ibv_query_gid(ctx, 1, 0, &g))
			DIE("the simulation's device");
		snprintf(key, sizeof(key), "rdmany-sim:%u", g.raw[14]);
		ibv_close_device(ctx);
		ibv_free_device_list(list);
	}
	for (int tries = 0;; tries++) {
		uint32_t l = create_id();
		struct rcm_bind_ip bd = { 0 };
		struct rcm_listen ln = { 0 };
		int err = 0;

		addr(&bd.addr, port);
		bd.id = l;
		ln.id = l;
		ln.backlog = 8;
		if (cmd(&bd, sizeof(bd), RCM_CMD_BIND_IP) || cmd(&ln, sizeof(ln), RCM_CMD_LISTEN))
			err = errno;
		if (!err) {
			lfd = socket(AF_INET, SOCK_STREAM, 0);
			addr(&a6, aport + RCM_PORT_OFFSET);
			setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
			if (lfd < 0 || bind(lfd, (struct sockaddr *)&a6, sizeof(struct sockaddr_in)) || listen(lfd, 16)) {
				err = errno;
				if (lfd >= 0)
					close(lfd);
				if (err != EADDRINUSE || tries >= 20)
					DIE("the program's listener: %s", strerror(err));
			} else {
				break;
			}
		} else if (err != EADDRINUSE || tries >= 20) {
			DIE("listener: %s", strerror(err));
		}
		destroy(l);			/* a port another process holds: draw another pair */
		port = 20000 + (int)(rnd() % 2700);
		aport = port + 1;
	}
	printf("test_cm_fuzz: seed %llu, %u s\n", (unsigned long long)seed, seconds);
	fflush(stdout);
	for (uint64_t end = now_ms() + seconds * 500ull; now_ms() < end; rounds_p++) {
		passive_round(port);
		drain();
	}
	for (uint64_t end = now_ms() + seconds * 500ull; now_ms() < end; rounds_a++)
		active_round(lfd, aport);
	usleep(2500 * 1000);	/* the handshakes in progress run out (2 s a step) */
	drain();
	final_check(port, key);
	close(lfd);
	rdmany_ucma_close(g_ch);
	snprintf(cmdline, sizeof(cmdline), "rm -rf %s", dir);
	if (system(cmdline))
		DIE("rm");
	printf("test_cm_fuzz: %lu passive rounds, %lu active rounds; the listener answers at the end: ok\n", rounds_p,
	       rounds_a);
	return 0;
}
