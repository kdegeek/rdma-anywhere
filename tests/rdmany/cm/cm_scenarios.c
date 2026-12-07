// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * cm_scenarios.c - the connection manager in user space (rdmany/cm) through rdma-core's own librdmacm, two
 * processes per scenario: a server and a client, as programs written to librdmacm are.
 *
 *   cm_scenarios [-a <address>] [-p <port>] [--sim <directory>] [scenario ...]     (default: all)
 *
 * -a: the address the server listens at and the client connects to (127.0.0.1). Unless RDMANY_CM_LISTEN is set, the
 * runner sets it to that address for the server (the default, "designated", needs a designated address). -p: the
 * first connection-manager port (each scenario takes the next); without it, each scenario draws a port that is free
 * (draw_port). Either way a server whose listener still meets "Address already in use" draws another and says it. --sim: the two processes are ports 24 and 28
 * of the engine's simulation in that directory (the program built over the engine's front, build-rdmacm.sh's
 * sim/cm_scenarios); without it they use whatever devices librdmacm finds (the module's software cable on a host,
 * the static/cm_scenarios build), and the manager finds the cable between them by its key.
 *
 * Scenarios (prefix cm- in the program's conventions; the names here are without it):
 *   connect      reliable connected, the asynchronous interface: 56 bytes of private data in the request, 196 in the
 *                reply, a message each way, the client disconnects, both see DISCONNECTED
 *   connect-uc   unreliable connected, the synchronous interface (rdma_create_ep, rdma_get_request), the server
 *                disconnects
 *   passive      a passive rdma_getaddrinfo, of no address and of -a's, comes back passive (RAI_PASSIVE, the
 *                address in ai_src_addr, none in ai_dst_addr); the server binds to the wildcard address it got, as
 *                cmatose and udaddy do, listens, and a client connects as in connect. On macOS, whose getaddrinfo
 *                leaves a result's ai_flags 0, it fails without rdmany/cm/patches/0002; on Linux the testing build
 *                cm_scenarios-gai0 (CM_TEST_GAI_RESULT_FLAGS0) gives every result ai_flags 0 as macOS does
 *   reject       the server rejects with 148 bytes: the client sees REJECTED, reason 28, the bytes
 *   nolistener   nobody listens: REJECTED with reason 8 (one device: the kernel's answer) or ADDR_ERROR (several:
 *                nothing tells which cable)
 *   timeout      a TCP listener that never answers: the connect ends UNREACHABLE (-ETIMEDOUT) within its bound
 *                (RDMANY_CM_TIMEOUT_MS=700), or the address cannot be resolved (several devices)
 *   garbage      bytes that are not the protocol, then a connection: the listener survives and connects
 *   peerdies     the server process ends without a word once connected: the client sees DISCONNECTED, and is
 *                not stopped (its queue pair was made through the manager: section 25 of the engine's design notes)
 *   fork-child   the client opens an event channel (starting the manager's thread), forks, and the child opens a
 *                fresh event channel and connects: exercises pthread_atfork() reset of manager state
 *   off          must fail: connect with RDMANY_CM=0 (the manager off, as a host with no manager)
 *
 * Exit 0 when every scenario asked for passed.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <infiniband/verbs.h>
#include <rdma/rdma_cma.h>
#include <rdma/rdma_verbs.h>

#define TCP_OFFSET 10000	/* rdmany/cm/rcm_wire.h, RCM_PORT_OFFSET */

#ifdef CM_TEST_GAI_RESULT_FLAGS0
/*
 * A testing build that gives Linux macOS's getaddrinfo, as far as librdmacm can tell: every result's ai_flags 0
 * (POSIX leaves them unspecified; glibc copies the request's, macOS does not). Linked with -Wl,--wrap=getaddrinfo
 * (build-rdmacm.sh's sim/cm_scenarios-gai0), so that librdmacm's own call comes here. With it, the scenario passive
 * fails on Linux without rdmany/cm/patches/0002 as it does on a Mac.
 */
int __real_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res);
int __wrap_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res);
int __wrap_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res)
{
	int ret = __real_getaddrinfo(node, service, hints, res);

	if (!ret)
		for (struct addrinfo *a = *res; a; a = a->ai_next)
			a->ai_flags = 0;
	return ret;
}
#endif

static const char *g_addr = "127.0.0.1";
static int g_port;
static unsigned int g_seed;
static const char *g_role = "runner";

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

/* a FAIL line, "  [role] FAIL file:line: " and the message, written whole */
static void __attribute__((format(printf, 3, 4))) fline_fail(const char *file, int line, const char *fmt, ...)
{
	char b[FLINE_MAX];
	va_list ap;
	size_t n;
	int k = snprintf(b, sizeof(b), "  [%s] FAIL %s:%d: ", g_role, file, line);

	n = k > 0 ? (size_t)k : 0;
	if (n < sizeof(b)) {
		va_start(ap, fmt);
		k = vsnprintf(b + n, sizeof(b) - n, fmt, ap);
		va_end(ap);
		n += k > 0 ? (size_t)k : 0;
	}
	fline_put(fileno(stderr), b, sizeof(b), n);
}

/* the server and the client fork from the runner and share its standard error: each FAIL line is written whole
 * (fline_fail), so that two failing at once do not cut into each other's lines */
#define FAIL(...) do { fline_fail(__FILE__, __LINE__, __VA_ARGS__); exit(1); } while (0)
#define CHECK(cond, ...) do { if (!(cond)) FAIL(#cond ": " __VA_ARGS__); } while (0)

static uint64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static void addr_of(struct sockaddr_storage *ss, int port)
{
	struct sockaddr_in *a4 = (struct sockaddr_in *)ss;
	struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)ss;

	memset(ss, 0, sizeof(*ss));
	if (inet_pton(AF_INET, g_addr, &a4->sin_addr) == 1) {
		a4->sin_family = AF_INET;
		a4->sin_port = htons((uint16_t)port);
	} else if (inet_pton(AF_INET6, g_addr, &a6->sin6_addr) == 1) {
		a6->sin6_family = AF_INET6;
		a6->sin6_port = htons((uint16_t)port);
	} else {
		FAIL("%s is not an IP address", g_addr);
	}
}

/*
 * A connection-manager port for a scenario: its TCP port (+ TCP_OFFSET) lies in 12000 to 31999, below the ports the
 * systems give outgoing connections (Linux 32768 on, macOS 49152 on), and is free now (bound once on 127.0.0.1 and
 * once on any address, then closed). Two runs at once on one host met "Address already in use" with fixed ports
 * (cm-timeout's listener, 2026-12-01). The runner draws one per scenario unless -p gives a base; a server whose
 * listener still meets EADDRINUSE draws again, and says the port it listens at with its readiness (say_ready).
 */
static int draw_port(void)
{
	if (!g_seed)
		g_seed = (unsigned int)getpid() * 2654435761u ^ (unsigned int)now_ms();
	for (int tries = 0; tries < 64; tries++) {
		int port, ok = 1;

		g_seed = g_seed * 1103515245u + 12345u;
		port = 2000 + (int)((g_seed >> 8) % 20000u);
		for (int k = 0; k < 2 && ok; k++) {
			struct sockaddr_in a;
			int fd = socket(AF_INET, SOCK_STREAM, 0);

			memset(&a, 0, sizeof(a));
			a.sin_family = AF_INET;
			a.sin_port = htons((uint16_t)(port + TCP_OFFSET));
			a.sin_addr.s_addr = htonl(k ? INADDR_ANY : INADDR_LOOPBACK);
			ok = fd >= 0 && !bind(fd, (struct sockaddr *)&a, sizeof(a));
			if (fd >= 0)
				close(fd);
		}
		if (ok)
			return port;
	}
	FAIL("no free connection-manager port in 64 draws");
}

/* the server listens (or is ready without a listener): the port it is at, for the runner to give the client */
static void say_ready(int ready)
{
	int32_t p = g_port;

	CHECK(write(ready, &p, sizeof(p)) == (ssize_t)sizeof(p), "ready");
}

/* after a listen that failed with err: EADDRINUSE draws another port (twenty times at most), anything else fails */
static void listen_failed(int err, int tries, const char *what)
{
	CHECK(err == EADDRINUSE && tries < 20, "%s: %s", what, strerror(err));
	g_port = draw_port();
}

/* The next event, which must be `want`, within ms. */
static struct rdma_cm_event *wait_event(struct rdma_event_channel *ec, enum rdma_cm_event_type want, int ms)
{
	struct pollfd p = { .fd = ec->fd, .events = POLLIN };
	struct rdma_cm_event *e;

	if (poll(&p, 1, ms) != 1)
		FAIL("no event in %d ms (waiting for %s)", ms, rdma_event_str(want));
	CHECK(!rdma_get_cm_event(ec, &e), "rdma_get_cm_event: %s", strerror(errno));
	if (e->event != want)
		FAIL("event %s (status %d), not %s", rdma_event_str(e->event), e->status, rdma_event_str(want));
	return e;
}

static void pattern(uint8_t *p, int n, uint8_t seed)
{
	for (int i = 0; i < n; i++)
		p[i] = (uint8_t)(seed + i * 7);
}

static int pattern_ok(const uint8_t *p, int n, uint8_t seed)
{
	for (int i = 0; i < n; i++)
		if (p[i] != (uint8_t)(seed + i * 7))
			return 0;
	return 1;
}

/* ---- a connection's verbs: a protection domain, a queue, a queue pair, a buffer ---- */

struct conn {
	struct ibv_pd *pd;
	struct ibv_cq *cq;
	struct ibv_mr *mr;
	char buf[2][256];	/* 0: receive, 1: send */
	unsigned int seen;	/* completions polled and not yet waited for, by wr_id (1: receive, 2: send) */
};

static void conn_make(struct conn *c, struct rdma_cm_id *id, enum ibv_qp_type type)
{
	struct ibv_qp_init_attr a;

	memset(c, 0, sizeof(*c));
	CHECK((c->pd = ibv_alloc_pd(id->verbs)), "ibv_alloc_pd: %s", strerror(errno));
	CHECK((c->cq = ibv_create_cq(id->verbs, 16, NULL, NULL, 0)), "ibv_create_cq: %s", strerror(errno));
	CHECK((c->mr = ibv_reg_mr(c->pd, c->buf, sizeof(c->buf), IBV_ACCESS_LOCAL_WRITE)), "ibv_reg_mr: %s",
	      strerror(errno));
	memset(&a, 0, sizeof(a));
	a.send_cq = c->cq;
	a.recv_cq = c->cq;
	a.qp_type = type;
	a.cap.max_send_wr = 4;
	a.cap.max_recv_wr = 4;
	a.cap.max_send_sge = 1;
	a.cap.max_recv_sge = 1;
	CHECK(!rdma_create_qp(id, c->pd, &a), "rdma_create_qp: %s", strerror(errno));
}

static void conn_post_recv(struct conn *c, struct rdma_cm_id *id)
{
	struct ibv_sge s = { (uintptr_t)c->buf[0], sizeof(c->buf[0]), c->mr->lkey };
	struct ibv_recv_wr w = { .wr_id = 1, .sg_list = &s, .num_sge = 1 }, *bad;

	CHECK(!ibv_post_recv(id->qp, &w, &bad), "ibv_post_recv");
}

static void conn_send(struct conn *c, struct rdma_cm_id *id, const char *msg)
{
	struct ibv_sge s = { (uintptr_t)c->buf[1], (uint32_t)strlen(msg) + 1, c->mr->lkey };
	struct ibv_send_wr w = { .wr_id = 2, .sg_list = &s, .num_sge = 1, .opcode = IBV_WR_SEND,
				 .send_flags = IBV_SEND_SIGNALED }, *bad;

	snprintf(c->buf[1], sizeof(c->buf[1]), "%s", msg);
	CHECK(!ibv_post_send(id->qp, &w, &bad), "ibv_post_send");
}

/* the completion of wr_id (1 or 2), within ms, whether it came before the one waited for or after (a reliable
 * send completes once the peer has taken it, possibly after the peer's answer has arrived); a receive's text in out */
static void conn_wait(struct conn *c, uint64_t wr_id, int ms, char *out, size_t n)
{
	uint64_t end = now_ms() + (uint64_t)ms;
	struct ibv_wc wc;

	for (;;) {
		int k = (c->seen & (1u << wr_id)) ? 0 : ibv_poll_cq(c->cq, 1, &wc);

		CHECK(k >= 0, "ibv_poll_cq");
		if (k == 1) {
			CHECK(wc.status == IBV_WC_SUCCESS, "completion %llu: %s", (unsigned long long)wc.wr_id,
			      ibv_wc_status_str(wc.status));
			CHECK(wc.wr_id == 1 || wc.wr_id == 2, "a completion of nothing posted: %llu",
			      (unsigned long long)wc.wr_id);
			c->seen |= 1u << wc.wr_id;
		}
		if (c->seen & (1u << wr_id)) {
			c->seen &= ~(1u << wr_id);
			if (out && n) {
				size_t l = strnlen(c->buf[0], n - 1);

				memcpy(out, c->buf[0], l);
				out[l] = '\0';
			}
			return;
		}
		if (now_ms() > end)
			FAIL("no completion %llu in %d ms", (unsigned long long)wr_id, ms);
		struct timespec t = { 0, 50000 };
		nanosleep(&t, NULL);
	}
}

static void conn_free(struct conn *c, struct rdma_cm_id *id)
{
	rdma_destroy_qp(id);
	ibv_dereg_mr(c->mr);
	ibv_destroy_cq(c->cq);
	ibv_dealloc_pd(c->pd);
}

/* ---- the server's and the client's beginnings ---- */

/* a listener at g_port (another port if that one is taken: g_port then says which) */
static struct rdma_cm_id *listen_at(struct rdma_event_channel *ec)
{
	for (int tries = 0;; tries++) {
		struct sockaddr_storage a;
		struct rdma_cm_id *l;
		int err;

		addr_of(&a, g_port);
		CHECK(!rdma_create_id(ec, &l, NULL, RDMA_PS_TCP), "rdma_create_id: %s", strerror(errno));
		CHECK(!rdma_bind_addr(l, (struct sockaddr *)&a), "rdma_bind_addr %s: %s", g_addr, strerror(errno));
		if (!rdma_listen(l, 4))
			return l;
		err = errno;
		rdma_destroy_id(l);
		listen_failed(err, tries, "rdma_listen");
	}
}

/* resolve address and route; NULL with *ev set to the failing event when resolution ends in an error event */
static struct rdma_cm_id *resolve(struct rdma_event_channel *ec, int port, int *ev, int *status)
{
	struct sockaddr_storage a;
	struct rdma_cm_id *id;
	struct rdma_cm_event *e;
	struct pollfd p = { .fd = ec->fd, .events = POLLIN };

	addr_of(&a, port);
	CHECK(!rdma_create_id(ec, &id, NULL, RDMA_PS_TCP), "rdma_create_id: %s", strerror(errno));
	CHECK(!rdma_resolve_addr(id, NULL, (struct sockaddr *)&a, 500), "rdma_resolve_addr: %s", strerror(errno));
	CHECK(poll(&p, 1, 5000) == 1, "no answer to the address resolution in 5 s");
	CHECK(!rdma_get_cm_event(ec, &e), "rdma_get_cm_event");
	if (e->event != RDMA_CM_EVENT_ADDR_RESOLVED) {
		*ev = e->event;
		*status = e->status;
		rdma_ack_cm_event(e);
		rdma_destroy_id(id);
		return NULL;
	}
	rdma_ack_cm_event(e);
	CHECK(id->verbs, "no device after ADDR_RESOLVED");
	CHECK(!rdma_resolve_route(id, 500), "rdma_resolve_route: %s", strerror(errno));
	rdma_ack_cm_event(wait_event(ec, RDMA_CM_EVENT_ROUTE_RESOLVED, 2000));
	return id;
}

/* ---- scenarios ---- */

/* connect's server once its listener l listens: one connection, served to its end */
static void serve_connection(struct rdma_event_channel *ec, struct rdma_cm_id *l)
{
	struct rdma_cm_id *id;
	struct rdma_cm_event *e;
	struct rdma_conn_param cp;
	uint8_t pd[196];
	char got[64];
	struct conn c;

	e = wait_event(ec, RDMA_CM_EVENT_CONNECT_REQUEST, 10000);
	CHECK(e->param.conn.private_data_len == 56, "the request's private data: %u bytes, not 56 (InfiniBand's, less "
	      "the manager's header)", e->param.conn.private_data_len);
	CHECK(pattern_ok(e->param.conn.private_data, 56, 3), "the request's private data is not what was sent");
	CHECK(e->listen_id == l, "listen_id");
	id = e->id;
	rdma_ack_cm_event(e);
	conn_make(&c, id, IBV_QPT_RC);
	conn_post_recv(&c, id);
	memset(&cp, 0, sizeof(cp));
	pattern(pd, sizeof(pd), 9);
	cp.private_data = pd;
	cp.private_data_len = sizeof(pd);
	CHECK(!rdma_accept(id, &cp), "rdma_accept: %s", strerror(errno));
	rdma_ack_cm_event(wait_event(ec, RDMA_CM_EVENT_ESTABLISHED, 10000));
	conn_wait(&c, 1, 10000, got, sizeof(got));
	CHECK(!strcmp(got, "ping"), "received '%s', not 'ping'", got);
	conn_send(&c, id, "pong");
	conn_wait(&c, 2, 10000, NULL, 0);
	rdma_ack_cm_event(wait_event(ec, RDMA_CM_EVENT_DISCONNECTED, 10000));
	CHECK(!rdma_disconnect(id), "rdma_disconnect (the DREP): %s", strerror(errno));
	conn_free(&c, id);
	CHECK(!rdma_destroy_id(id), "rdma_destroy_id");
}

static void connect_server(int ready)
{
	struct rdma_event_channel *ec = rdma_create_event_channel();
	struct rdma_cm_id *l;

	CHECK(ec, "rdma_create_event_channel: %s", strerror(errno));
	l = listen_at(ec);
	say_ready(ready);
	serve_connection(ec, l);
	CHECK(!rdma_destroy_id(l), "rdma_destroy_id (listener)");
	rdma_destroy_event_channel(ec);
}

static void connect_client(void)
{
	struct rdma_event_channel *ec = rdma_create_event_channel();
	struct rdma_cm_id *id;
	struct rdma_cm_event *e;
	struct rdma_conn_param cp;
	uint8_t pd[56];
	char got[64];
	int ev = 0, st = 0;
	struct conn c;

	CHECK(ec, "rdma_create_event_channel: %s", strerror(errno));
	id = resolve(ec, g_port, &ev, &st);
	CHECK(id, "address resolution ended with %s (status %d)", rdma_event_str(ev), st);
	conn_make(&c, id, IBV_QPT_RC);
	conn_post_recv(&c, id);
	memset(&cp, 0, sizeof(cp));
	pattern(pd, sizeof(pd), 3);
	cp.private_data = pd;
	cp.private_data_len = sizeof(pd);
	cp.retry_count = 7;
	cp.rnr_retry_count = 7;
	CHECK(!rdma_connect(id, &cp), "rdma_connect: %s", strerror(errno));
	e = wait_event(ec, RDMA_CM_EVENT_ESTABLISHED, 10000);
	CHECK(e->param.conn.private_data_len == 196, "the reply's private data: %u bytes, not 196",
	      e->param.conn.private_data_len);
	CHECK(pattern_ok(e->param.conn.private_data, 196, 9), "the reply's private data is not what was sent");
	rdma_ack_cm_event(e);
	conn_send(&c, id, "ping");
	conn_wait(&c, 2, 10000, NULL, 0);
	conn_wait(&c, 1, 10000, got, sizeof(got));
	CHECK(!strcmp(got, "pong"), "received '%s', not 'pong'", got);
	CHECK(!rdma_disconnect(id), "rdma_disconnect: %s", strerror(errno));
	rdma_ack_cm_event(wait_event(ec, RDMA_CM_EVENT_DISCONNECTED, 5000));
	conn_free(&c, id);
	CHECK(!rdma_destroy_id(id), "rdma_destroy_id");
	rdma_destroy_event_channel(ec);
}

/* unreliable connected, the synchronous interface */
static struct rdma_addrinfo *uc_addrinfo(int passive)
{
	struct rdma_addrinfo hints, *res;
	char port[16];

	memset(&hints, 0, sizeof(hints));
	hints.ai_port_space = RDMA_PS_TCP;
	hints.ai_qp_type = IBV_QPT_UC;
	if (passive)
		hints.ai_flags = RAI_PASSIVE;
	snprintf(port, sizeof(port), "%d", g_port);
	CHECK(!rdma_getaddrinfo(g_addr, port, &hints, &res), "rdma_getaddrinfo: %s", strerror(errno));
	return res;
}

static void uc_server(int ready)
{
	struct rdma_addrinfo *res;
	struct rdma_cm_id *l, *id;
	char got[64];
	struct conn c;

	for (int tries = 0;; tries++) {
		int err;

		res = uc_addrinfo(1);
		CHECK(!rdma_create_ep(&l, res, NULL, NULL), "rdma_create_ep: %s", strerror(errno));
		if (!rdma_listen(l, 2))
			break;
		err = errno;
		rdma_destroy_ep(l);
		rdma_freeaddrinfo(res);
		listen_failed(err, tries, "rdma_listen");
	}
	say_ready(ready);
	CHECK(!rdma_get_request(l, &id), "rdma_get_request: %s", strerror(errno));
	CHECK(id->qp_type == IBV_QPT_UC, "the request's identifier is of type %d, not UC", id->qp_type);
	conn_make(&c, id, IBV_QPT_UC);
	conn_post_recv(&c, id);
	CHECK(!rdma_accept(id, NULL), "rdma_accept: %s", strerror(errno));
	conn_wait(&c, 1, 10000, got, sizeof(got));
	CHECK(!strcmp(got, "uc-ping"), "received '%s'", got);
	conn_send(&c, id, "uc-pong");
	conn_wait(&c, 2, 10000, NULL, 0);
	/* the server ends it: the synchronous interface waits for the DREP */
	CHECK(!rdma_disconnect(id), "rdma_disconnect: %s", strerror(errno));
	conn_free(&c, id);
	rdma_destroy_ep(id);
	rdma_destroy_ep(l);
	rdma_freeaddrinfo(res);
}

static void uc_client(void)
{
	struct rdma_addrinfo *res = uc_addrinfo(0);
	struct rdma_cm_id *id;
	struct rdma_cm_event *e;
	char got[64];
	struct conn c;

	CHECK(!rdma_create_ep(&id, res, NULL, NULL), "rdma_create_ep: %s", strerror(errno));
	CHECK(id->verbs, "no device");
	conn_make(&c, id, IBV_QPT_UC);
	conn_post_recv(&c, id);
	CHECK(!rdma_connect(id, NULL), "rdma_connect: %s", strerror(errno));
	conn_send(&c, id, "uc-ping");
	conn_wait(&c, 2, 10000, NULL, 0);
	conn_wait(&c, 1, 10000, got, sizeof(got));
	CHECK(!strcmp(got, "uc-pong"), "received '%s'", got);
	/* the server's DREQ: a synchronous identifier reads it on its own channel */
	CHECK(!rdma_get_cm_event(id->channel, &e), "rdma_get_cm_event");
	CHECK(e->event == RDMA_CM_EVENT_DISCONNECTED, "event %s, not DISCONNECTED", rdma_event_str(e->event));
	rdma_ack_cm_event(e);
	CHECK(!rdma_disconnect(id), "rdma_disconnect (the DREP): %s", strerror(errno));
	conn_free(&c, id);
	rdma_destroy_ep(id);
	rdma_freeaddrinfo(res);
}

/* A passive rdma_getaddrinfo of node (NULL: no address) must come back passive: RAI_PASSIVE, an address in
 * ai_src_addr and none in ai_dst_addr. librdmacm took "passive" from getaddrinfo's result, whose ai_flags macOS
 * leaves 0 (patches/0002). */
static struct rdma_addrinfo *passive_addrinfo(const char *node)
{
	struct rdma_addrinfo hints, *res;
	char port[16];

	memset(&hints, 0, sizeof(hints));
	hints.ai_flags = RAI_PASSIVE;
	hints.ai_port_space = RDMA_PS_TCP;
	snprintf(port, sizeof(port), "%d", g_port);
	CHECK(!rdma_getaddrinfo(node, port, &hints, &res), "rdma_getaddrinfo(%s, %s, RAI_PASSIVE): %s",
	      node ? node : "NULL", port, strerror(errno));
	CHECK(res->ai_flags & RAI_PASSIVE, "rdma_getaddrinfo(%s, RAI_PASSIVE) came back active (ai_flags 0x%x): the "
	      "address went to ai_dst_addr", node ? node : "NULL", (unsigned int)res->ai_flags);
	CHECK(res->ai_src_addr && res->ai_src_len, "rdma_getaddrinfo(%s, RAI_PASSIVE): no ai_src_addr",
	      node ? node : "NULL");
	CHECK(!res->ai_dst_addr && !res->ai_dst_len, "rdma_getaddrinfo(%s, RAI_PASSIVE): an ai_dst_addr",
	      node ? node : "NULL");
	CHECK(res->ai_src_addr->sa_family == AF_INET || res->ai_src_addr->sa_family == AF_INET6,
	      "rdma_getaddrinfo(%s, RAI_PASSIVE): address family %d", node ? node : "NULL", res->ai_src_addr->sa_family);
	return res;
}

static int addr_is_wildcard(const struct sockaddr *a)
{
	if (a->sa_family == AF_INET)
		return ((const struct sockaddr_in *)a)->sin_addr.s_addr == htonl(INADDR_ANY);
	return a->sa_family == AF_INET6 && IN6_IS_ADDR_UNSPECIFIED(&((const struct sockaddr_in6 *)a)->sin6_addr);
}

/* The same family, address and port (not the bytes: BSD's sin_len, and padding, may differ). */
static int same_addr(const struct sockaddr *a, const struct sockaddr_storage *b)
{
	if (a->sa_family != b->ss_family)
		return 0;
	if (a->sa_family == AF_INET)
		return ((const struct sockaddr_in *)a)->sin_addr.s_addr == ((const struct sockaddr_in *)b)->sin_addr.s_addr &&
		       ((const struct sockaddr_in *)a)->sin_port == ((const struct sockaddr_in *)b)->sin_port;
	return !memcmp(&((const struct sockaddr_in6 *)a)->sin6_addr, &((const struct sockaddr_in6 *)b)->sin6_addr, 16) &&
	       ((const struct sockaddr_in6 *)a)->sin6_port == ((const struct sockaddr_in6 *)b)->sin6_port;
}

static void passive_server(int ready)
{
	struct rdma_event_channel *ec = rdma_create_event_channel();
	struct rdma_addrinfo *any, *at;
	struct sockaddr_storage want;
	struct rdma_cm_id *l;

	CHECK(ec, "rdma_create_event_channel: %s", strerror(errno));
	for (int tries = 0;; tries++) {
		int err;

		any = passive_addrinfo(NULL);
		at = passive_addrinfo(g_addr);
		CHECK(addr_is_wildcard(any->ai_src_addr), "rdma_getaddrinfo(NULL, RAI_PASSIVE): not the wildcard address");
		addr_of(&want, g_port);
		CHECK(same_addr(at->ai_src_addr, &want), "rdma_getaddrinfo(%s, RAI_PASSIVE): ai_src_addr is not %s port %d",
		      g_addr, g_addr, g_port);
		/* the server of cmatose and udaddy: the wildcard address it was given, then listen (RDMANY_CM_LISTEN, set
		 * by the runner, says where a listener may be reached) */
		CHECK(!rdma_create_id(ec, &l, NULL, RDMA_PS_TCP), "rdma_create_id: %s", strerror(errno));
		CHECK(!rdma_bind_addr(l, any->ai_src_addr), "rdma_bind_addr (the wildcard address): %s", strerror(errno));
		if (!rdma_listen(l, 4))
			break;
		err = errno;
		rdma_destroy_id(l);
		rdma_freeaddrinfo(at);
		rdma_freeaddrinfo(any);
		listen_failed(err, tries, "rdma_listen");
	}
	say_ready(ready);
	serve_connection(ec, l);
	CHECK(!rdma_destroy_id(l), "rdma_destroy_id (listener)");
	rdma_destroy_event_channel(ec);
	rdma_freeaddrinfo(at);
	rdma_freeaddrinfo(any);
}

static void reject_server(int ready)
{
	struct rdma_event_channel *ec = rdma_create_event_channel();
	struct rdma_cm_id *l, *id;
	struct rdma_cm_event *e;
	uint8_t pd[148];

	CHECK(ec, "rdma_create_event_channel");
	l = listen_at(ec);
	say_ready(ready);
	e = wait_event(ec, RDMA_CM_EVENT_CONNECT_REQUEST, 10000);
	id = e->id;
	rdma_ack_cm_event(e);
	pattern(pd, sizeof(pd), 21);
	CHECK(!rdma_reject(id, pd, sizeof(pd)), "rdma_reject: %s", strerror(errno));
	CHECK(!rdma_destroy_id(id), "rdma_destroy_id");
	CHECK(!rdma_destroy_id(l), "rdma_destroy_id (listener)");
	rdma_destroy_event_channel(ec);
}

static void reject_client(void)
{
	struct rdma_event_channel *ec = rdma_create_event_channel();
	struct rdma_cm_id *id;
	struct rdma_cm_event *e;
	struct rdma_conn_param cp;
	int ev = 0, st = 0;
	struct conn c;

	CHECK(ec, "rdma_create_event_channel");
	id = resolve(ec, g_port, &ev, &st);
	CHECK(id, "address resolution ended with %s (status %d)", rdma_event_str(ev), st);
	conn_make(&c, id, IBV_QPT_RC);
	memset(&cp, 0, sizeof(cp));
	CHECK(!rdma_connect(id, &cp), "rdma_connect: %s", strerror(errno));
	e = wait_event(ec, RDMA_CM_EVENT_REJECTED, 10000);
	CHECK(e->status == 28, "reject reason %d, not 28 (consumer)", e->status);
	CHECK(e->param.conn.private_data_len == 148 && pattern_ok(e->param.conn.private_data, 148, 21),
	      "the reject's private data: %u bytes", e->param.conn.private_data_len);
	rdma_ack_cm_event(e);
	conn_free(&c, id);
	CHECK(!rdma_destroy_id(id), "rdma_destroy_id");
	rdma_destroy_event_channel(ec);
}

static void nobody(int ready)
{
	say_ready(ready);
}

static void nolistener_client(void)
{
	struct rdma_event_channel *ec = rdma_create_event_channel();
	struct rdma_cm_id *id;
	struct rdma_cm_event *e;
	struct rdma_conn_param cp;
	int ev = 0, st = 0;
	struct conn c;

	CHECK(ec, "rdma_create_event_channel");
	id = resolve(ec, g_port, &ev, &st);
	if (!id) {
		CHECK(ev == RDMA_CM_EVENT_ADDR_ERROR, "address resolution ended with %s", rdma_event_str(ev));
		rdma_destroy_event_channel(ec);
		return;
	}
	conn_make(&c, id, IBV_QPT_RC);
	memset(&cp, 0, sizeof(cp));
	CHECK(!rdma_connect(id, &cp), "rdma_connect: %s", strerror(errno));
	e = wait_event(ec, RDMA_CM_EVENT_REJECTED, 5000);
	CHECK(e->status == 8, "reject reason %d, not 8 (no listener)", e->status);
	rdma_ack_cm_event(e);
	conn_free(&c, id);
	rdma_destroy_id(id);
	rdma_destroy_event_channel(ec);
}

/* a TCP listener at the manager's port that takes connections and says nothing */
static void mute_server(int ready)
{
	struct sockaddr_storage a;
	int fd, one = 1, held[8], n = 0;
	uint64_t end;

	for (int tries = 0;; tries++) {
		int err;

		addr_of(&a, g_port + TCP_OFFSET);
		fd = socket(a.ss_family, SOCK_STREAM, 0);
		CHECK(fd >= 0, "socket");
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (!bind(fd, (struct sockaddr *)&a, a.ss_family == AF_INET ? sizeof(struct sockaddr_in) :
			  sizeof(struct sockaddr_in6)) && !listen(fd, 8))
			break;
		err = errno;
		close(fd);
		listen_failed(err, tries, "bind or listen");
	}
	say_ready(ready);
	end = now_ms() + 6000;
	while (now_ms() < end) {
		struct pollfd p = { .fd = fd, .events = POLLIN };

		if (poll(&p, 1, 100) == 1 && n < 8)
			held[n++] = accept(fd, NULL, NULL);
	}
	while (n)
		close(held[--n]);
	close(fd);
}

static void timeout_client(void)
{
	struct rdma_event_channel *ec;
	struct rdma_cm_id *id;
	struct rdma_cm_event *e;
	struct rdma_conn_param cp;
	int ev = 0, st = 0;
	uint64_t t0;
	struct conn c;

	setenv("RDMANY_CM_TIMEOUT_MS", "700", 1);
	ec = rdma_create_event_channel();
	CHECK(ec, "rdma_create_event_channel");
	id = resolve(ec, g_port, &ev, &st);
	if (!id) {
		CHECK(ev == RDMA_CM_EVENT_ADDR_ERROR, "address resolution ended with %s", rdma_event_str(ev));
		rdma_destroy_event_channel(ec);
		return;
	}
	conn_make(&c, id, IBV_QPT_RC);
	memset(&cp, 0, sizeof(cp));
	t0 = now_ms();
	CHECK(!rdma_connect(id, &cp), "rdma_connect: %s", strerror(errno));
	e = wait_event(ec, RDMA_CM_EVENT_UNREACHABLE, 3000);
	CHECK(e->status == -ETIMEDOUT, "status %d, not -ETIMEDOUT", e->status);
	CHECK(now_ms() - t0 >= 600 && now_ms() - t0 < 2500, "the bound was 700 ms: %llu ms",
	      (unsigned long long)(now_ms() - t0));
	rdma_ack_cm_event(e);
	conn_free(&c, id);
	rdma_destroy_id(id);
	rdma_destroy_event_channel(ec);
}

static void garbage_client(void)
{
	struct sockaddr_storage a;
	static const char junk[] = "GET / HTTP/1.0\r\n\r\nnot the connection manager's protocol at all, sixty-four";
	int fd;

	addr_of(&a, g_port + TCP_OFFSET);
	fd = socket(a.ss_family, SOCK_STREAM, 0);
	CHECK(fd >= 0, "socket");
	CHECK(!connect(fd, (struct sockaddr *)&a, a.ss_family == AF_INET ? sizeof(struct sockaddr_in) :
		       sizeof(struct sockaddr_in6)), "connect: %s", strerror(errno));
	CHECK(write(fd, junk, sizeof(junk)) == (ssize_t)sizeof(junk), "write");
	{
		char b[256];
		uint64_t end = now_ms() + 3000;
		int closed = 0;

		/* the listener closes it (what it said first, its challenge, is read and dropped) */
		while (!closed && now_ms() < end) {
			struct pollfd p = { .fd = fd, .events = POLLIN };

			if (poll(&p, 1, 100) == 1)
				closed = read(fd, b, sizeof(b)) <= 0;
		}
		CHECK(closed, "the listener did not close a connection that spoke another protocol");
	}
	close(fd);
	connect_client();
}

static void peerdies_server(int ready)
{
	struct rdma_event_channel *ec = rdma_create_event_channel();
	struct rdma_cm_id *l, *id;
	struct rdma_cm_event *e;
	struct conn c;

	CHECK(ec, "rdma_create_event_channel");
	l = listen_at(ec);
	say_ready(ready);
	e = wait_event(ec, RDMA_CM_EVENT_CONNECT_REQUEST, 10000);
	id = e->id;
	rdma_ack_cm_event(e);
	conn_make(&c, id, IBV_QPT_RC);
	CHECK(!rdma_accept(id, NULL), "rdma_accept");
	rdma_ack_cm_event(wait_event(ec, RDMA_CM_EVENT_ESTABLISHED, 10000));
	(void)l;
	_exit(0);	/* no word: the process ends */
}

static void peerdies_client(void)
{
	struct rdma_event_channel *ec = rdma_create_event_channel();
	struct rdma_cm_id *id;
	struct rdma_conn_param cp;
	int ev = 0, st = 0;
	struct conn c;

	CHECK(ec, "rdma_create_event_channel");
	id = resolve(ec, g_port, &ev, &st);
	CHECK(id, "address resolution ended with %s (status %d)", rdma_event_str(ev), st);
	conn_make(&c, id, IBV_QPT_RC);
	memset(&cp, 0, sizeof(cp));
	CHECK(!rdma_connect(id, &cp), "rdma_connect");
	rdma_ack_cm_event(wait_event(ec, RDMA_CM_EVENT_ESTABLISHED, 10000));
	rdma_ack_cm_event(wait_event(ec, RDMA_CM_EVENT_DISCONNECTED, 3000));
	/* stay a while: a policy that stopped the process for the lost peer would show here */
	sleep(6);
	CHECK(!rdma_disconnect(id), "rdma_disconnect");
	conn_free(&c, id);
	rdma_destroy_id(id);
	rdma_destroy_event_channel(ec);
}

static void fork_client(void)
{
	struct rdma_event_channel *ec = rdma_create_event_channel();
	pid_t child;
	int st = 0;

	CHECK(ec, "rdma_create_event_channel before fork");
	child = fork();
	CHECK(child >= 0, "fork: %s", strerror(errno));
	if (!child) {
		alarm(20);
		connect_client();
		_exit(0);
	}
	CHECK(waitpid(child, &st, 0) == child, "waitpid: %s", strerror(errno));
	CHECK(WIFEXITED(st) && !WEXITSTATUS(st), "forked child exited 0x%x", st);
	rdma_destroy_event_channel(ec);
}

static void off_server(int ready)
{
	setenv("RDMANY_CM", "0", 1);
	say_ready(ready);
	CHECK(rdma_create_event_channel(), "rdma_create_event_channel: %s (RDMANY_CM=0)", strerror(errno));
}

static void off_client(void)
{
	setenv("RDMANY_CM", "0", 1);
	connect_client();
}

/* ---- the runner ---- */

struct scenario {
	const char *name;
	void (*server)(int ready);
	void (*client)(void);
	int must_fail;
};

static const struct scenario g_scen[] = {
	{ "connect", connect_server, connect_client, 0 },
	{ "connect-uc", uc_server, uc_client, 0 },
	{ "passive", passive_server, connect_client, 0 },
	{ "reject", reject_server, reject_client, 0 },
	{ "nolistener", nobody, nolistener_client, 0 },
	{ "timeout", mute_server, timeout_client, 0 },
	{ "garbage", connect_server, garbage_client, 0 },
	{ "peerdies", peerdies_server, peerdies_client, 0 },
	{ "fork-child", connect_server, fork_client, 0 },
	{ "off", off_server, off_client, 1 },
};

static const char *g_sim;

static void child_env(int simport)
{
	char v[512];

	if (g_sim) {
		snprintf(v, sizeof(v), "%s:%d", g_sim, simport);
		setenv("RDMANY_SIM", v, 1);
		setenv("RDMANY_SIM_GROUP", "24,28", 1);
		setenv("RDMANY_BACKEND", "sim", 1);
	}
	alarm(30);
}

static int run(const struct scenario *s)
{
	int p[2], st, failed = 0;
	pid_t srv, cli, w;
	int32_t port;
	uint64_t t0 = now_ms();

	CHECK(!pipe(p), "pipe");
	srv = fork();
	if (!srv) {
		g_role = "server";
		close(p[0]);
		child_env(24);
		if (!getenv("RDMANY_CM_LISTEN"))
			setenv("RDMANY_CM_LISTEN", g_addr, 1);
		s->server(p[1]);
		exit(0);
	}
	close(p[1]);
	if (read(p[0], &port, sizeof(port)) != (ssize_t)sizeof(port))
		failed = 1;	/* the server failed before it listened */
	else
		g_port = port;	/* where it listens: another port than the one drawn when that one was taken */
	close(p[0]);
	cli = failed ? -1 : fork();
	if (!cli) {
		g_role = "client";
		child_env(28);
		s->client();
		exit(0);
	}
	for (int n = cli > 0 ? 2 : 1; n > 0; n--) {
		w = wait(&st);
		if (w < 0)
			break;
		if (!WIFEXITED(st) || WEXITSTATUS(st)) {
			if (!failed && !s->must_fail)
				fprintf(stderr, "  the %s ended with status 0x%x\n", w == srv ? "server" : "client", st);
			failed = 1;
			kill(srv, SIGKILL);
			if (cli > 0)
				kill(cli, SIGKILL);
		}
	}
	int ok = s->must_fail ? failed : !failed;

	printf("cm-%-12s %s (%llu ms)%s\n", s->name, ok ? "ok" : "FAILED", (unsigned long long)(now_ms() - t0),
	       s->must_fail ? "  [failure expected and seen]" : "");
	fflush(stdout);
	return !ok;
}

int main(int argc, char **argv)
{
	int failures = 0, named = 0, base = 0;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-a") && i + 1 < argc)
			g_addr = argv[++i];
		else if (!strcmp(argv[i], "-p") && i + 1 < argc)
			base = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--sim") && i + 1 < argc)
			g_sim = argv[++i];
		else
			named++;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (size_t k = 0; k < sizeof(g_scen) / sizeof(g_scen[0]); k++) {
		int want = !named;

		for (int i = 1; i < argc; i++) {
			if (!strcmp(argv[i], "-a") || !strcmp(argv[i], "-p") || !strcmp(argv[i], "--sim")) {
				i++;
				continue;
			}
			want |= !strcmp(argv[i], g_scen[k].name) || (!strncmp(argv[i], "cm-", 3) &&
								      !strcmp(argv[i] + 3, g_scen[k].name));
		}
		if (!want)
			continue;
		g_port = base ? base + (int)k : draw_port();
		failures += run(&g_scen[k]);
	}
	printf(failures ? "cm_scenarios: %d scenario(s) FAILED\n" : "cm_scenarios: all scenarios ok\n", failures);
	return failures != 0;
}
