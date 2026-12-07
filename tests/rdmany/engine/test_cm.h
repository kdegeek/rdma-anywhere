/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * test_cm.h - the connection manager's scenarios in the engine's suite (prefix cm-), included by test_verbs.c.
 *
 * The manager (rdmany/cm/rcm.c, linked into test_verbs with the engine front's seam, rcm_sys_engine.c) is driven
 * through the commands librdmacm writes to it (rcm_abi.h), as librdmacm would, by the small client below: an event
 * channel, identifiers, the queue pair moved by the attributes the manager gives. librdmacm itself, over this same
 * simulation, is tests/rdmany/sys/macos/cm_scenarios.c (build-rdmacm.sh's sim/cm_scenarios).
 *
 * Each scenario's processes listen and connect on 127.0.0.1 (RDMANY_CM_LISTEN=127.0.0.1, unless the scenario sets
 * RDMANY_DESIGNATED, which makes 127.0.0.1 a designated address), at a connection-manager port drawn from the
 * fabric directory's name, so that two runs side by side do not meet.
 */
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>

#include "rcm.h"
#include "rcm_abi.h"
#include "rcm_wire.h"

/* The scenario's connection-manager port, the same in its processes: RCM_TEST_PORT, which run_scenario sets from
 * cm_pick_port before it forks them; else, as before, a number from the scenario's directory. */
static int cm_port(void)
{
	const char *v = getenv("RCM_TEST_PORT");
	uint32_t h = 2166136261u;

	if (v && *v)
		return atoi(v);
	for (const char *p = g_dir; *p; p++)
		h = (h ^ (uint8_t)*p) * 16777619u;
	return 7400 + (int)(h % 30000);
}

/* A free port for a scenario, picked in the parent before the scenario's processes fork. Its TCP port (the
 * connection-manager port plus RCM_PORT_OFFSET) lies in 12000 to 31999: below the range Linux takes outgoing
 * connections' ports from (32768 on) and macOS's (49152 on), so no connection of the machine can be holding it, and
 * it binds now on 127.0.0.1 and on any address (each socket closed again). A fixed port named from the scenario's
 * directory met "Address already in use" about once in a hundred runs on a busy host. 0: none found. */
static int cm_pick_port(void)
{
	static unsigned seed;

	if (!seed)
		seed = (unsigned)getpid() * 2654435761u ^ (unsigned)now_ms();
	for (int tries = 0; tries < 256; tries++) {
		int tcp, ok = 1;

		seed = seed * 1103515245u + 12345u;
		tcp = 12000 + (int)((seed >> 8) % 20000u);
		for (int k = 0; k < 2 && ok; k++) {
			struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)tcp) };
			int fd = socket(AF_INET, SOCK_STREAM, 0);

			a.sin_addr.s_addr = htonl(k ? INADDR_ANY : INADDR_LOOPBACK);
			ok = fd >= 0 && !bind(fd, (struct sockaddr *)&a, sizeof(a));
			if (fd >= 0)
				close(fd);
		}
		if (ok)
			return tcp - RCM_PORT_OFFSET;
	}
	return 0;
}

static void cm_env(void)
{
	if (!getenv("RDMANY_DESIGNATED"))
		setenv("RDMANY_CM_LISTEN", "127.0.0.1", 0);
}

static int cm_try(int fd, void *cmd, size_t len, uint32_t op)
{
	struct rcm_hdr *h = cmd;

	h->cmd = op;
	h->in = (uint16_t)(len - sizeof(*h));
	h->out = 0;
	return rdmany_ucma_write(fd, cmd, len) == (ssize_t)len ? 0 : errno;
}

static int cm_open(void)
{
	int fd;

	cm_env();
	fd = rdmany_ucma_open();
	/* ENODEV named as such: the manager's refusal (off, no device: cm-off, cm-devices-none), in the same words on
	 * every system */
	CHECK(fd >= 0, "an event channel: %s%s", errno == ENODEV ? "ENODEV, " : "", strerror(errno));
	return fd;
}

static uint32_t cm_create(int fd, uint64_t uid, uint16_t ps, uint8_t qpt)
{
	struct rcm_create_id c = { 0 };
	struct rcm_create_id_resp r = { 0 };

	c.uid = uid;
	c.response = (uintptr_t)&r;
	c.out = sizeof(r);
	c.ps = ps;
	c.qp_type = qpt;
	c.cmd = RCM_CMD_CREATE_ID;
	c.in = sizeof(c) - sizeof(struct rcm_hdr);
	CHECK(rdmany_ucma_write(fd, &c, sizeof(c)) == sizeof(c), "CREATE_ID: %s", strerror(errno));
	return r.id;
}

static void cm_addr(struct sockaddr_in6 *a6, const char *ip, int port)
{
	struct sockaddr_in *a = (struct sockaddr_in *)a6;

	memset(a6, 0, sizeof(*a6));
	a->sin_family = AF_INET;
	a->sin_port = htons((uint16_t)port);
	if (ip)
		CHECK(inet_pton(AF_INET, ip, &a->sin_addr) == 1, "address %s", ip);
}

static void cm_bind(int fd, uint32_t id, const char *ip, int port)
{
	struct rcm_bind_ip b = { 0 };

	cm_addr(&b.addr, ip, port);
	b.id = id;
	CHECK(!cm_try(fd, &b, sizeof(b), RCM_CMD_BIND_IP), "BIND_IP");
}

static void cm_listen(int fd, uint32_t id, int backlog)
{
	struct rcm_listen l = { 0 };

	l.id = id;
	l.backlog = (uint32_t)backlog;
	CHECK(!cm_try(fd, &l, sizeof(l), RCM_CMD_LISTEN), "LISTEN: %s", strerror(errno));
}

static void cm_resolve(int fd, uint32_t id, const char *ip, int port, uint32_t ms)
{
	struct rcm_resolve_ip r = { 0 };

	cm_addr(&r.dst_addr, ip, port);
	r.id = id;
	r.timeout_ms = ms;
	CHECK(!cm_try(fd, &r, sizeof(r), RCM_CMD_RESOLVE_IP), "RESOLVE_IP: %s", strerror(errno));
}

static void cm_route(int fd, uint32_t id)
{
	struct rcm_resolve_route r = { 0 };

	r.id = id;
	r.timeout_ms = 1000;
	CHECK(!cm_try(fd, &r, sizeof(r), RCM_CMD_RESOLVE_ROUTE), "RESOLVE_ROUTE: %s", strerror(errno));
}

/* The next event, which must be `want` (when want >= 0), within ms. */
static void cm_event(int fd, int want, int ms, struct rcm_event_resp *ev)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	struct rcm_get_event g = { 0 };

	CHECK(poll(&p, 1, ms) == 1, "no event in %d ms (waiting for %d)", ms, want);
	memset(ev, 0, sizeof(*ev));
	g.response = (uintptr_t)ev;
	g.out = sizeof(*ev);
	g.cmd = RCM_CMD_GET_EVENT;
	g.in = sizeof(g) - sizeof(struct rcm_hdr);
	CHECK(rdmany_ucma_write(fd, &g, sizeof(g)) == sizeof(g), "GET_EVENT: %s", strerror(errno));
	CHECK(want < 0 || (int)ev->event == want, "event %u (status %d), not %d", ev->event, (int)ev->status, want);
}

static void cm_conn_param(struct rcm_conn_param *cp, uint32_t qpn, uint8_t seed, unsigned int len)
{
	memset(cp, 0, sizeof(*cp));
	cp->qp_num = qpn;
	cp->valid = 1;
	cp->retry_count = 7;
	cp->rnr_retry_count = 7;
	cp->private_data_len = (uint8_t)len;
	for (unsigned int i = 0; i < len; i++)
		cp->private_data[i] = (uint8_t)(seed + i * 7);
}

static int cm_pd_ok(const uint8_t *p, unsigned int len, uint8_t seed)
{
	for (unsigned int i = 0; i < len; i++)
		if (p[i] != (uint8_t)(seed + i * 7))
			return 0;
	return 1;
}

static void cm_connect(int fd, uint32_t id, uint32_t qpn, uint8_t seed, unsigned int len)
{
	struct rcm_connect c = { 0 };

	cm_conn_param(&c.conn_param, qpn, seed, len);
	c.id = id;
	CHECK(!cm_try(fd, &c, sizeof(c), RCM_CMD_CONNECT), "CONNECT: %s", strerror(errno));
}

/* the passive side's accept (uid != 0), or the active side's after the reply (uid 0: the RTU) */
static void cm_accept(int fd, uint32_t id, uint64_t uid, uint32_t qpn, uint8_t seed, unsigned int len)
{
	struct rcm_accept a = { 0 };

	if (uid)
		cm_conn_param(&a.conn_param, qpn, seed, len);
	a.uid = uid;
	a.id = id;
	CHECK(!cm_try(fd, &a, sizeof(a), RCM_CMD_ACCEPT), "ACCEPT: %s", strerror(errno));
}

static void cm_reject(int fd, uint32_t id, uint8_t seed, unsigned int len)
{
	struct rcm_reject r = { 0 };

	r.id = id;
	r.private_data_len = (uint8_t)len;
	for (unsigned int i = 0; i < len; i++)
		r.private_data[i] = (uint8_t)(seed + i * 7);
	CHECK(!cm_try(fd, &r, sizeof(r), RCM_CMD_REJECT), "REJECT: %s", strerror(errno));
}

static void cm_disconnect(int fd, uint32_t id)
{
	struct rcm_disconnect d = { 0 };

	d.id = id;
	CHECK(!cm_try(fd, &d, sizeof(d), RCM_CMD_DISCONNECT), "DISCONNECT: %s", strerror(errno));
}

static uint32_t cm_destroy(int fd, uint32_t id)
{
	struct rcm_destroy_id d = { 0 };
	struct rcm_destroy_id_resp r = { 0 };

	d.id = id;
	d.response = (uintptr_t)&r;
	d.out = sizeof(r);
	d.cmd = RCM_CMD_DESTROY_ID;
	d.in = sizeof(d) - sizeof(struct rcm_hdr);
	CHECK(rdmany_ucma_write(fd, &d, sizeof(d)) == sizeof(d), "DESTROY_ID: %s", strerror(errno));
	return r.events_reported;
}

/* the queue pair to `state`, by the attributes the manager gives for identifier id */
static void cm_move_qp(int fd, uint32_t id, struct ibv_qp *qp, enum ibv_qp_state state)
{
	struct rcm_init_qp_attr c = { 0 };
	struct rcm_qp_attr r;
	struct ibv_qp_attr a;

	memset(&r, 0, sizeof(r));
	c.id = id;
	c.qp_state = state;
	c.response = (uintptr_t)&r;
	c.out = sizeof(r);
	c.cmd = RCM_CMD_INIT_QP_ATTR;
	c.in = sizeof(c) - sizeof(struct rcm_hdr);
	CHECK(rdmany_ucma_write(fd, &c, sizeof(c)) == sizeof(c), "INIT_QP_ATTR %d: %s", state, strerror(errno));
	memset(&a, 0, sizeof(a));
	a.qp_state = r.qp_state;
	a.path_mtu = r.path_mtu;
	a.qkey = r.qkey;
	a.rq_psn = r.rq_psn;
	a.sq_psn = r.sq_psn;
	a.dest_qp_num = r.dest_qp_num;
	a.qp_access_flags = r.qp_access_flags;
	memcpy(a.ah_attr.grh.dgid.raw, r.ah_attr.dgid, 16);
	a.ah_attr.grh.sgid_index = r.ah_attr.sgid_index;
	a.ah_attr.grh.hop_limit = r.ah_attr.hop_limit;
	a.ah_attr.dlid = r.ah_attr.dlid;
	a.ah_attr.is_global = r.ah_attr.is_global;
	a.ah_attr.port_num = r.ah_attr.port_num;
	a.pkey_index = r.pkey_index;
	a.max_rd_atomic = r.max_rd_atomic;
	a.max_dest_rd_atomic = r.max_dest_rd_atomic;
	a.min_rnr_timer = r.min_rnr_timer;
	a.port_num = r.port_num;
	a.timeout = r.timeout;
	a.retry_cnt = r.retry_cnt;
	a.rnr_retry = r.rnr_retry;
	CHECK(!ibv_modify_qp(qp, &a, (int)r.qp_attr_mask), "modify_qp to %d", state);
}

/* ---- a queue pair for a connection ---- */

struct cmq {
	struct host h;
	struct ibv_cq *cq;
	struct ibv_qp *qp;
	struct ibv_mr *mr;
	char buf[2][128];
	unsigned int seen;
};

static void cmq_make(struct cmq *q, enum ibv_qp_type type)
{
	struct ibv_qp_init_attr a;

	host_open(&q->h);
	q->cq = ibv_create_cq(q->h.ctx, 16, NULL, NULL, 0);
	CHECK(q->cq, "create_cq");
	q->mr = ibv_reg_mr(q->h.pd, q->buf, sizeof(q->buf), IBV_ACCESS_LOCAL_WRITE);
	CHECK(q->mr, "reg_mr");
	memset(&a, 0, sizeof(a));
	a.send_cq = a.recv_cq = q->cq;
	a.qp_type = type;
	a.cap.max_send_wr = a.cap.max_recv_wr = 4;
	a.cap.max_send_sge = a.cap.max_recv_sge = 1;
	q->qp = ibv_create_qp(q->h.pd, &a);
	CHECK(q->qp, "create_qp");
	q->seen = 0;
}

static void cmq_recv(struct cmq *q)
{
	struct ibv_sge s = { (uintptr_t)q->buf[0], sizeof(q->buf[0]), q->mr->lkey };
	struct ibv_recv_wr w = { .wr_id = 1, .sg_list = &s, .num_sge = 1 }, *bad;

	CHECK(!ibv_post_recv(q->qp, &w, &bad), "post_recv");
}

static void cmq_send(struct cmq *q, const char *msg)
{
	struct ibv_sge s = { (uintptr_t)q->buf[1], (uint32_t)strlen(msg) + 1, q->mr->lkey };
	struct ibv_send_wr w = { .wr_id = 2, .sg_list = &s, .num_sge = 1, .opcode = IBV_WR_SEND,
				 .send_flags = IBV_SEND_SIGNALED }, *bad;

	snprintf(q->buf[1], sizeof(q->buf[1]), "%s", msg);
	CHECK(!ibv_post_send(q->qp, &w, &bad), "post_send");
}

/* completion wr_id (1: the receive, 2: the send), seen before or after the other */
static void cmq_wait(struct cmq *q, unsigned int wr_id)
{
	uint64_t end = now_ms() + 10000;
	struct ibv_wc wc;

	while (!(q->seen & (1u << wr_id))) {
		int n = ibv_poll_cq(q->cq, 1, &wc);

		CHECK(n >= 0, "poll_cq");
		if (n == 1) {
			CHECK(wc.status == IBV_WC_SUCCESS, "completion %llu: %s", (unsigned long long)wc.wr_id,
			      ibv_wc_status_str(wc.status));
			q->seen |= 1u << wc.wr_id;
		} else {
			CHECK(now_ms() < end, "no completion %u in 10 s", wr_id);
			nap_ms(0);
		}
	}
	q->seen &= ~(1u << wr_id);
}

static void cmq_free(struct cmq *q)
{
	ibv_destroy_qp(q->qp);
	ibv_dereg_mr(q->mr);
	ibv_destroy_cq(q->cq);
	host_close(&q->h);
}

/* ---- scenarios ---- */

static enum ibv_qp_type g_cm_qpt = IBV_QPT_RC;

/* connect: the passive side, a message each way, the active side disconnects */
static void sc_cm_connect_a(void)
{
	int fd = cm_open();
	uint32_t l = cm_create(fd, 0x1111, RCM_PS_TCP, (uint8_t)g_cm_qpt), c;
	struct rcm_event_resp ev;
	struct cmq q;

	cm_bind(fd, l, "127.0.0.1", cm_port());
	cm_listen(fd, l, 4);
	oob_put("cm-listening", 1);
	cm_event(fd, RCM_EV_CONNECT_REQUEST, 10000, &ev);
	CHECK(ev.uid == 0x1111, "a request's uid is its listener's: %llx", (unsigned long long)ev.uid);
	CHECK(ev.param.conn.private_data_len == 56 && cm_pd_ok(ev.param.conn.private_data, 56, 3),
	      "the request's private data (%u bytes)", ev.param.conn.private_data_len);
	c = ev.id;
	cmq_make(&q, g_cm_qpt);
	CHECK(ev.param.conn.qp_num != 0, "the request names the peer's queue pair");
	cm_move_qp(fd, c, q.qp, IBV_QPS_INIT);
	cmq_recv(&q);
	cm_move_qp(fd, c, q.qp, IBV_QPS_RTR);
	cm_move_qp(fd, c, q.qp, IBV_QPS_RTS);
	cm_accept(fd, c, 0x2222, q.qp->qp_num, 9, 196);
	cm_event(fd, RCM_EV_ESTABLISHED, 10000, &ev);
	CHECK(ev.uid == 0x2222 && ev.id == c, "ESTABLISHED is the accepted identifier's");
	cmq_wait(&q, 1);
	CHECK(!strcmp(q.buf[0], "ping"), "received '%s'", q.buf[0]);
	cmq_send(&q, "pong");
	cmq_wait(&q, 2);
	cm_event(fd, RCM_EV_DISCONNECTED, 10000, &ev);
	cm_disconnect(fd, c);	/* the DREP */
	CHECK(cm_destroy(fd, c) == 2, "the accepted identifier had two events reported");
	CHECK(cm_destroy(fd, l) == 1, "the listener had one event reported");
	cmq_free(&q);
	rdmany_ucma_close(fd);
}

static void sc_cm_connect_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_create(fd, 0x3333, RCM_PS_TCP, (uint8_t)g_cm_qpt);
	struct rcm_event_resp ev;
	struct cmq q;

	oob_get("cm-listening", 10000);
	cm_resolve(fd, id, "127.0.0.1", cm_port(), 1000);
	cm_event(fd, RCM_EV_ADDR_RESOLVED, 5000, &ev);
	cm_route(fd, id);
	cm_event(fd, RCM_EV_ROUTE_RESOLVED, 5000, &ev);
	cmq_make(&q, g_cm_qpt);
	cm_move_qp(fd, id, q.qp, IBV_QPS_INIT);
	cmq_recv(&q);
	cm_connect(fd, id, q.qp->qp_num, 3, 56);
	cm_event(fd, RCM_EV_CONNECT_RESPONSE, 10000, &ev);
	CHECK(ev.param.conn.private_data_len == 196 && cm_pd_ok(ev.param.conn.private_data, 196, 9),
	      "the reply's private data (%u bytes)", ev.param.conn.private_data_len);
	cm_move_qp(fd, id, q.qp, IBV_QPS_RTR);
	cm_move_qp(fd, id, q.qp, IBV_QPS_RTS);
	cm_accept(fd, id, 0, 0, 0, 0);	/* the RTU */
	cmq_send(&q, "ping");
	cmq_wait(&q, 2);
	cmq_wait(&q, 1);
	CHECK(!strcmp(q.buf[0], "pong"), "received '%s'", q.buf[0]);
	cm_disconnect(fd, id);
	cm_event(fd, RCM_EV_DISCONNECTED, 5000, &ev);
	cmq_free(&q);
	cm_destroy(fd, id);
	rdmany_ucma_close(fd);
}

static void sc_cm_uc_a(void)
{
	g_cm_qpt = IBV_QPT_UC;
	sc_cm_connect_a();
}

static void sc_cm_uc_b(void)
{
	g_cm_qpt = IBV_QPT_UC;
	sc_cm_connect_b();
}

static void sc_cm_reject_a(void)
{
	int fd = cm_open();
	uint32_t l = cm_create(fd, 1, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	cm_bind(fd, l, "127.0.0.1", cm_port());
	cm_listen(fd, l, 4);
	oob_put("cm-listening", 1);
	cm_event(fd, RCM_EV_CONNECT_REQUEST, 10000, &ev);
	cm_reject(fd, ev.id, 21, 148);
	cm_destroy(fd, ev.id);
	oob_get("cm-done", 10000);
	cm_destroy(fd, l);
	rdmany_ucma_close(fd);
}

static void sc_cm_reject_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_create(fd, 2, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	oob_get("cm-listening", 10000);
	cm_resolve(fd, id, "127.0.0.1", cm_port(), 1000);
	cm_event(fd, RCM_EV_ADDR_RESOLVED, 5000, &ev);
	cm_route(fd, id);
	cm_event(fd, RCM_EV_ROUTE_RESOLVED, 5000, &ev);
	cm_connect(fd, id, 0x123, 3, 0);
	cm_event(fd, RCM_EV_REJECTED, 10000, &ev);
	CHECK(ev.status == RCM_REJ_CONSUMER, "reason %d, not 28", (int)ev.status);
	CHECK(ev.param.conn.private_data_len == 148 && cm_pd_ok(ev.param.conn.private_data, 148, 21),
	      "the reject's private data (%u bytes)", ev.param.conn.private_data_len);
	oob_put("cm-done", 1);
	cm_destroy(fd, id);
	rdmany_ucma_close(fd);
}

/* nobody listens: with the one device of a process, the address resolves and the connect is refused (reason 8) */
static void sc_cm_nolistener_a(void)
{
	oob_put("cm-listening", 1);
}

static void sc_cm_nolistener_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_create(fd, 2, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	oob_get("cm-listening", 10000);
	cm_resolve(fd, id, "127.0.0.1", cm_port(), 300);
	cm_event(fd, RCM_EV_ADDR_RESOLVED, 5000, &ev);
	cm_route(fd, id);
	cm_event(fd, RCM_EV_ROUTE_RESOLVED, 5000, &ev);
	cm_connect(fd, id, 0x123, 3, 0);
	cm_event(fd, RCM_EV_REJECTED, 5000, &ev);
	CHECK(ev.status == RCM_REJ_INVALID_SID, "reason %d, not 8 (no listener)", (int)ev.status);
	cm_destroy(fd, id);
	rdmany_ucma_close(fd);
}

/* a listener with a backlog of one that takes nothing: the second request is refused (reason 3) */
static void sc_cm_backlog_a(void)
{
	int fd = cm_open();
	uint32_t l = cm_create(fd, 1, RCM_PS_TCP, IBV_QPT_RC);

	cm_bind(fd, l, "127.0.0.1", cm_port());
	cm_listen(fd, l, 1);
	oob_put("cm-listening", 1);
	oob_get("cm-done", 15000);
	cm_destroy(fd, l);	/* its request not taken goes with it */
	rdmany_ucma_close(fd);
}

static void cm_request_only(int expect_reject)
{
	int fd = cm_open();
	uint32_t id = cm_create(fd, 2, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;
	struct pollfd p = { .fd = fd, .events = POLLIN };

	cm_resolve(fd, id, "127.0.0.1", cm_port(), 1000);
	cm_event(fd, RCM_EV_ADDR_RESOLVED, 5000, &ev);
	cm_route(fd, id);
	cm_event(fd, RCM_EV_ROUTE_RESOLVED, 5000, &ev);
	cm_connect(fd, id, 0x123, 3, 0);
	if (expect_reject) {
		cm_event(fd, RCM_EV_REJECTED, 5000, &ev);
		CHECK(ev.status == RCM_REJ_NO_RESOURCES, "reason %d, not 3", (int)ev.status);
	} else {
		CHECK(poll(&p, 1, 500) == 0, "an event for a request the listener never took");
	}
	cm_destroy(fd, id);
	rdmany_ucma_close(fd);
}

static void sc_cm_backlog_b(void)
{
	oob_get("cm-listening", 10000);
	cm_request_only(0);
	oob_put("cm-first", 1);
}

static void sc_cm_backlog_c(void)
{
	oob_get("cm-first", 10000);
	cm_request_only(1);
	oob_put("cm-done", 1);
}

static int cm_raw_closed(int s, int ms);

/* bytes that are not the protocol: the listener closes that connection and goes on */
static void sc_cm_garbage_b(void)
{
	static const char junk[] = "GET / HTTP/1.0\r\n\r\nnot the connection manager's protocol at all, sixty-four";
	struct sockaddr_in6 a6;
	char b[16];
	int s;
	struct pollfd p;

	oob_get("cm-listening", 10000);
	cm_addr(&a6, "127.0.0.1", cm_port() + RCM_PORT_OFFSET);
	s = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(s >= 0 && !connect(s, (struct sockaddr *)&a6, sizeof(struct sockaddr_in)), "connect: %s", strerror(errno));
	CHECK(write(s, junk, sizeof(junk)) == (ssize_t)sizeof(junk), "write");
	(void)p;
	(void)b;
	CHECK(cm_raw_closed(s, 3000), "the listener did not close it");
	close(s);
	sc_cm_connect_b();
}

/* a designated address (RDMANY_DESIGNATED=127.0.0.1): the listener on any address is reached there, the default
 * RDMANY_CM_LISTEN; the client's route leaves from it, which names the device with no probe. No queue pair: the
 * exchange alone, with numbers that stand for queue pairs. */
static void sc_cm_designated_a(void)
{
	int fd = cm_open();
	uint32_t l = cm_create(fd, 1, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	CHECK(!getenv("RDMANY_CM_LISTEN"), "the default listening rule is the one tried");
	cm_bind(fd, l, NULL, cm_port());	/* any address */
	cm_listen(fd, l, 4);
	oob_put("cm-listening", 1);
	cm_event(fd, RCM_EV_CONNECT_REQUEST, 10000, &ev);
	cm_accept(fd, ev.id, 7, 0x456, 9, 0);
	cm_event(fd, RCM_EV_ESTABLISHED, 10000, &ev);
	cm_event(fd, RCM_EV_DISCONNECTED, 10000, &ev);
	cm_disconnect(fd, ev.id);
	cm_destroy(fd, ev.id);
	cm_destroy(fd, l);
	rdmany_ucma_close(fd);
}

static void sc_cm_designated_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_create(fd, 2, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	oob_get("cm-listening", 10000);
	cm_resolve(fd, id, "127.0.0.1", cm_port(), 1000);
	cm_event(fd, RCM_EV_ADDR_RESOLVED, 5000, &ev);
	cm_route(fd, id);
	cm_event(fd, RCM_EV_ROUTE_RESOLVED, 5000, &ev);
	cm_connect(fd, id, 0x123, 3, 0);
	cm_event(fd, RCM_EV_CONNECT_RESPONSE, 10000, &ev);
	CHECK(ev.param.conn.qp_num == 0x456, "the reply names the accepted queue pair: %x", ev.param.conn.qp_num);
	cm_accept(fd, id, 0, 0, 0, 0);
	cm_disconnect(fd, id);
	cm_event(fd, RCM_EV_DISCONNECTED, 5000, &ev);
	cm_destroy(fd, id);
	rdmany_ucma_close(fd);
}

/* ---- what fd 2 receives while fn runs (the manager's lines) ---- */

static void cm_capture(void (*fn)(void *), void *arg, char *out, size_t n)
{
	int p[2], saved = dup(2);
	ssize_t k;
	size_t at = 0;

	CHECK(saved >= 0 && !pipe(p), "capture");
	fflush(stderr);
	dup2(p[1], 2);
	close(p[1]);
	fn(arg);
	fflush(stderr);
	dup2(saved, 2);
	close(saved);
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	while (at + 1 < n && (k = read(p[0], out + at, n - 1 - at)) > 0)
		at += (size_t)k;
	out[at] = '\0';
	close(p[0]);
}

/* B2b of the protection review: a routed process (RDMANY_NODE) gets no event channel, and is told why */
static void cm_try_open(void *arg)
{
	*(int *)arg = rdmany_ucma_open();
}

static void sc_cm_routed(void)
{
	char said[1024];
	int fd = 0;

	setenv("RDMANY_NODE", "3", 1);
	cm_env();
	cm_capture(cm_try_open, &fd, said, sizeof(said));
	CHECK(fd < 0 && errno == ENODEV, "a routed process got an event channel (%d)", fd);
	CHECK(strstr(said, "RDMANY_NODE=3: routed peers are not served through librdmacm"), "the line: %s", said);
}

/* B2a: a queue pair of a served device whose provider has no rdmanydv_qp_reads_status (the engine's front has none)
 * is said to keep the default policy, once per process */
static void cm_qp_made(void *arg)
{
	rdmany_ucma_qp_made(arg);
}

static void sc_cm_nomarker(void)
{
	int fd = cm_open();
	char said[1024];
	struct cmq q;

	cmq_make(&q, IBV_QPT_RC);
	cm_capture(cm_qp_made, q.qp, said, sizeof(said));
	CHECK(strstr(said, "rdmanydv_qp_reads_status was not found") && strstr(said, "keeps the provider's default "
	      "failure policy"), "the line for a queue pair whose provider cannot be told: %s", said);
	cm_capture(cm_qp_made, q.qp, said, sizeof(said));
	CHECK(said[0] == '\0', "said twice: %s", said);
	cmq_free(&q);
	rdmany_ucma_close(fd);
}

/* ---- a raw peer of the protocol (rcm_wire.h), for the scenarios that need a peer that misbehaves ---- */

static int raw_listen(int port)
{
	struct sockaddr_in6 a6;
	int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;

	cm_addr(&a6, "127.0.0.1", port + RCM_PORT_OFFSET);
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	CHECK(fd >= 0 && !bind(fd, (struct sockaddr *)&a6, sizeof(struct sockaddr_in)) && !listen(fd, 8),
	      "raw listener: %s", strerror(errno));
	return fd;
}

/* the next frame from fd within ms: its type and payload length (payload in p, at most n), -1 at EOF or time-out */
static int raw_frame(int fd, int ms, uint8_t *p, size_t n, uint32_t *len)
{
	uint8_t h[RCM_FRAME_HDR], type;
	size_t got = 0;
	uint64_t end = now_ms() + (uint64_t)ms;

	while (got < RCM_FRAME_HDR) {
		struct pollfd q = { .fd = fd, .events = POLLIN };
		ssize_t k;

		if (poll(&q, 1, (int)(end > now_ms() ? end - now_ms() : 0)) != 1)
			return -1;
		if ((k = read(fd, h + got, RCM_FRAME_HDR - got)) <= 0)
			return -1;
		got += (size_t)k;
	}
	if (rcm_unframe(h, &type, len) || *len > n)
		return -1;
	for (got = 0; got < *len;) {
		size_t want = *len - got;
		ssize_t k = read(fd, p + got, want < RCM_PAYLOAD_MAX ? want : RCM_PAYLOAD_MAX);

		if (k <= 0 || (size_t)k > want)
			return -1;
		got += (size_t)k;
	}
	return type;
}

static void raw_send(int fd, uint8_t type, const uint8_t *p, uint32_t len)
{
	uint8_t f[RCM_FRAME_HDR + RCM_PAYLOAD_MAX];

	rcm_frame(f, type, len);
	memcpy(f + RCM_FRAME_HDR, p, len);
	CHECK(write(fd, f, RCM_FRAME_HDR + len) == (ssize_t)(RCM_FRAME_HDR + len), "raw send");
}

/* A rogue listener, which does not hold the cable's key: it answers every HELLO with a cable the client never
 * offered (index 9: a process of the simulation has one device), then with the client's own cable and a proof
 * of zeros. The client refuses both answers: each probe ends ADDR_ERROR (-EPROTO). */
static void sc_cm_rogue_a(void)
{
	int l = raw_listen(cm_port()), served = 0;
	uint64_t end = now_ms() + 8000;

	oob_put("cm-listening", 1);
	while (served < 2 && now_ms() < end) {
		struct pollfd q = { .fd = l, .events = POLLIN };
		uint8_t p[RCM_PAYLOAD_MAX], ns[RCM_NONCE] = { 1, 2, 3 }, r[RCM_REPLY_LEN] = { 0 };
		uint32_t len;
		int c;

		if (poll(&q, 1, 100) != 1)
			continue;
		c = accept(l, NULL, NULL);
		raw_send(c, RCM_MSG_CHALLENGE, ns, RCM_NONCE);
		if (raw_frame(c, 2000, p, sizeof(p), &len) == RCM_MSG_HELLO) {
			r[1] = served ? 0 : 9;		/* the cable: not offered, then the client's own */
			r[2] = 1;			/* an end other than the client's */
			r[RCM_REPLY_LEN - 1] = IBV_MTU_4096;
			raw_send(c, RCM_MSG_HELLO_REPLY, r, sizeof(r));
			served++;
		}
		nap_ms(200);
		close(c);
	}
	oob_get("cm-done", 10000);
	close(l);
}

static void sc_cm_rogue_b(void)
{
	int fd = cm_open();
	struct rcm_event_resp ev;

	oob_get("cm-listening", 10000);
	for (int i = 0; i < 2; i++) {
		uint32_t id = cm_create(fd, 2, RCM_PS_TCP, IBV_QPT_RC);

		cm_resolve(fd, id, "127.0.0.1", cm_port(), 1000);
		cm_event(fd, RCM_EV_ADDR_ERROR, 5000, &ev);
		CHECK((int)ev.status == -EPROTO, "answer %d: status %d, not -EPROTO", i, (int)ev.status);
		cm_destroy(fd, id);
	}
	oob_put("cm-done", 1);
	rdmany_ucma_close(fd);
}

/* Closing an event channel with identifiers still on it destroys them, as the kernel does: the peer of its
 * connection hears the end, and nothing is written into the descriptor, which a new file takes. */
static void sc_cm_chanclose_a(void)
{
	int fd = cm_open(), p[2];
	uint32_t l = cm_create(fd, 1, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;
	char b;

	cm_bind(fd, l, "127.0.0.1", cm_port());
	cm_listen(fd, l, 4);
	oob_put("cm-listening", 1);
	cm_event(fd, RCM_EV_CONNECT_REQUEST, 10000, &ev);
	cm_accept(fd, ev.id, 7, 0x456, 9, 0);
	cm_event(fd, RCM_EV_ESTABLISHED, 10000, &ev);
	CHECK(rdmany_ucma_close(fd) == 0, "close");	/* the listener and the connection still there */
	CHECK(!pipe(p), "pipe");
	oob_put("cm-closed", 1);
	oob_get("cm-done", 10000);
	nap_ms(300);
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	CHECK(read(p[0], &b, 1) < 0 && errno == EAGAIN, "something was written into a descriptor the channel had");
	close(p[0]);
	close(p[1]);
}

static void sc_cm_chanclose_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_create(fd, 2, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	oob_get("cm-listening", 10000);
	cm_resolve(fd, id, "127.0.0.1", cm_port(), 1000);
	cm_event(fd, RCM_EV_ADDR_RESOLVED, 5000, &ev);
	cm_route(fd, id);
	cm_event(fd, RCM_EV_ROUTE_RESOLVED, 5000, &ev);
	cm_connect(fd, id, 0x123, 3, 0);
	cm_event(fd, RCM_EV_CONNECT_RESPONSE, 10000, &ev);
	cm_accept(fd, id, 0, 0, 0, 0);
	oob_get("cm-closed", 10000);
	cm_event(fd, RCM_EV_DISCONNECTED, 5000, &ev);	/* the server's identifiers went with its channel */
	cm_disconnect(fd, id);
	oob_put("cm-done", 1);
	cm_destroy(fd, id);
	rdmany_ucma_close(fd);
}

/* ---- resource limits (the protection review's F2, F3) ---- */

/* An accepted request whose requester never confirms it (no RTU) ends UNREACHABLE (-ETIMEDOUT) within the bound
 * (RDMANY_CM_TIMEOUT_MS=500 in the scenario): it does not hold a queue pair, and its channel, for ever. */
static void sc_cm_rtu_a(void)
{
	int fd = cm_open();
	uint32_t l = cm_create(fd, 1, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;
	uint64_t t0;

	cm_bind(fd, l, "127.0.0.1", cm_port());
	cm_listen(fd, l, 4);
	oob_put("cm-listening", 1);
	cm_event(fd, RCM_EV_CONNECT_REQUEST, 10000, &ev);
	t0 = now_ms();
	cm_accept(fd, ev.id, 7, 0x456, 9, 0);
	cm_event(fd, RCM_EV_UNREACHABLE, 5000, &ev);
	CHECK((int)ev.status == -ETIMEDOUT, "status %d, not -ETIMEDOUT", (int)ev.status);
	CHECK(now_ms() - t0 >= 400 && now_ms() - t0 < 3000, "the bound was 500 ms: %llu ms",
	      (unsigned long long)(now_ms() - t0));
	oob_put("cm-done", 1);
	cm_destroy(fd, ev.id);
	cm_destroy(fd, l);
	rdmany_ucma_close(fd);
}

static void sc_cm_rtu_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_create(fd, 2, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	oob_get("cm-listening", 10000);
	cm_resolve(fd, id, "127.0.0.1", cm_port(), 1000);
	cm_event(fd, RCM_EV_ADDR_RESOLVED, 5000, &ev);
	cm_route(fd, id);
	cm_event(fd, RCM_EV_ROUTE_RESOLVED, 5000, &ev);
	cm_connect(fd, id, 0x123, 3, 0);
	cm_event(fd, RCM_EV_CONNECT_RESPONSE, 10000, &ev);
	/* no RTU: the reply is never confirmed */
	oob_get("cm-done", 10000);
	cm_destroy(fd, id);
	rdmany_ucma_close(fd);
}

/* Every session socket of the manager keeps itself alive (SO_KEEPALIVE; on Linux 10 s idle): the connected TCP
 * sockets of this process, once a connection is established. */
static void cm_check_keepalive(const char *who)
{
	int n = 0;

	for (int fd = 3; fd < 1024; fd++) {
		int type = 0, ka = 0;
		socklen_t len = sizeof(type);
		struct sockaddr_storage peer;
		socklen_t plen = sizeof(peer);

		if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) || type != SOCK_STREAM)
			continue;
		if (getpeername(fd, (struct sockaddr *)&peer, &plen) || peer.ss_family != AF_INET)
			continue;
		len = sizeof(ka);
		CHECK(!getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &ka, &len) && ka, "%s: socket %d without keep-alive", who, fd);
#ifdef TCP_KEEPIDLE
		len = sizeof(ka);
		CHECK(!getsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &ka, &len) && ka == 10, "%s: socket %d idle %d", who, fd, ka);
#endif
		n++;
	}
	CHECK(n >= 1, "%s: no connected TCP socket of the manager found", who);
}

static void sc_cm_keepalive_a(void)
{
	int fd = cm_open();
	uint32_t l = cm_create(fd, 1, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	cm_bind(fd, l, "127.0.0.1", cm_port());
	cm_listen(fd, l, 4);
	oob_put("cm-listening", 1);
	cm_event(fd, RCM_EV_CONNECT_REQUEST, 10000, &ev);
	cm_accept(fd, ev.id, 7, 0x456, 9, 0);
	cm_event(fd, RCM_EV_ESTABLISHED, 10000, &ev);
	cm_check_keepalive("the passive side");
	oob_put("cm-checked", 1);
	cm_event(fd, RCM_EV_DISCONNECTED, 10000, &ev);
	cm_disconnect(fd, ev.id);
	cm_destroy(fd, ev.id);
	cm_destroy(fd, l);
	rdmany_ucma_close(fd);
}

static void sc_cm_keepalive_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_create(fd, 2, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	oob_get("cm-listening", 10000);
	cm_resolve(fd, id, "127.0.0.1", cm_port(), 1000);
	cm_event(fd, RCM_EV_ADDR_RESOLVED, 5000, &ev);
	cm_route(fd, id);
	cm_event(fd, RCM_EV_ROUTE_RESOLVED, 5000, &ev);
	cm_connect(fd, id, 0x123, 3, 0);
	cm_event(fd, RCM_EV_CONNECT_RESPONSE, 10000, &ev);
	cm_accept(fd, id, 0, 0, 0, 0);
	cm_check_keepalive("the active side");
	oob_get("cm-checked", 10000);
	cm_disconnect(fd, id);
	cm_event(fd, RCM_EV_DISCONNECTED, 5000, &ev);
	cm_destroy(fd, id);
	rdmany_ucma_close(fd);
}

/* One source holds at most four handshakes of a process: a fifth connection from it is closed at once, with
 * nothing said; the four are closed when their step's time (2 s) runs out; then the listener serves again. */
static int cm_raw_connect(void)
{
	struct sockaddr_in6 a6;
	int s = socket(AF_INET, SOCK_STREAM, 0);

	cm_addr(&a6, "127.0.0.1", cm_port() + RCM_PORT_OFFSET);
	CHECK(s >= 0 && !connect(s, (struct sockaddr *)&a6, sizeof(struct sockaddr_in)), "connect: %s", strerror(errno));
	return s;
}

/* whether the listener closed s within ms (EOF); what it sent before is read and dropped */
static int cm_raw_closed(int s, int ms)
{
	uint64_t end = now_ms() + (uint64_t)ms;
	char b[256];

	for (;;) {
		struct pollfd q = { .fd = s, .events = POLLIN };
		int left = (int)(end > now_ms() ? end - now_ms() : 0);

		if (poll(&q, 1, left) != 1)
			return 0;
		if (read(s, b, sizeof(b)) <= 0)
			return 1;
	}
}

/* Four handshakes at a time from one source: a fifth connection waits, unanswered, and gets its challenge once one
 * of the four ends (here at its step's time limit), then ends the same way; a burst waits instead of failing. */
static void sc_cm_limits_b(void)
{
	uint8_t p[RCM_PAYLOAD_MAX];
	uint32_t len;
	int s[5];

	oob_get("cm-listening", 10000);
	for (int i = 0; i < 5; i++)
		s[i] = cm_raw_connect();
	for (int i = 0; i < 4; i++)
		CHECK(raw_frame(s[i], 1000, p, sizeof(p), &len) == RCM_MSG_CHALLENGE, "handshake %d got no challenge", i);
	{
		struct pollfd q = { .fd = s[4], .events = POLLIN };

		CHECK(poll(&q, 1, 500) == 0, "a fifth handshake from one source was answered or closed while four were under "
		      "way (it must wait)");
	}
	for (int i = 0; i < 4; i++)
		CHECK(cm_raw_closed(s[i], 3000), "handshake %d was not closed when its step's time ran out", i);
	CHECK(raw_frame(s[4], 2000, p, sizeof(p), &len) == RCM_MSG_CHALLENGE, "the fifth got no challenge once a slot "
	      "freed");
	CHECK(cm_raw_closed(s[4], 3000), "the fifth was not closed when its own step's time ran out");
	for (int i = 0; i < 5; i++)
		close(s[i]);
	sc_cm_designated_b();	/* then a real connection: the listener serves again */
}

/* cm-relisten: a listener destroyed and made again at once on the same port listens, three times, each time after
 * a connection that the manager closed first (so that it, the listening side, holds that connection's TIME_WAIT):
 * the manager's listening sockets take SO_REUSEADDR, as a restarted application needs. */
static void sc_cm_relisten(void)
{
	int fd = cm_open();

	for (int round = 0; round < 3; round++) {
		uint32_t l = cm_create(fd, 10 + (uint64_t)round, RCM_PS_TCP, IBV_QPT_RC);
		uint8_t f[RCM_FRAME_HDR];
		int s;

		cm_bind(fd, l, "127.0.0.1", cm_port());
		cm_listen(fd, l, 4);
		s = cm_raw_connect();
		rcm_frame(f, 0, 0);		/* a frame of type 0: the manager closes the connection at once */
		CHECK(write(s, f, sizeof(f)) == (ssize_t)sizeof(f), "write");
		CHECK(cm_raw_closed(s, 3000), "round %d: the manager did not close the connection", round);
		close(s);
		cm_destroy(fd, l);
	}
	rdmany_ucma_close(fd);
	oob_put("cm-done", 1);
}

/* the cable's other end, there so that the manager finds the cable up */
static void sc_cm_relisten_b(void)
{
	struct host h;

	host_open(&h);
	oob_get("cm-done", 30000);
	host_close(&h);
}

/* ---- the challenge and response (rcm_wire.h version 2; the protection review's F1) ---- */

static int hex_eq(const uint8_t *d, size_t n, const char *hex)
{
	char got[2 * 64 + 1];

	for (size_t i = 0; i < n; i++)
		snprintf(got + 2 * i, 3, "%02x", d[i]);
	return !strcmp(got, hex);
}

/* SHA-256 against FIPS 180-2's vectors and the lengths around a block's padding (55, 56, 64, 112, 119 bytes, a
 * million); HMAC-SHA256 against RFC 4231's test cases 1 to 4, 6 and 7. */
static void sc_cm_crypto(void)
{
	static const struct { size_t n; char c; const char *msg, *hex; } sv[] = {
		{ 0, 0, "", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855" },
		{ 0, 0, "abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" },
		{ 0, 0, "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
		  "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1" },
		{ 0, 0, "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrs"
			"mnopqrstnopqrstu", "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1" },
		{ 55, 'a', NULL, "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318" },
		{ 56, 'a', NULL, "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a" },
		{ 64, 'a', NULL, "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb" },
		{ 119, 'a', NULL, "31eba51c313a5c08226adf18d4a359cfdfd8d2e816b13f4af952f7ea6584dcfb" },
		{ 1000000, 'a', NULL, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0" },
	};
	static const struct { size_t klen; uint8_t kfill; int kseq; const char *data; size_t dlen; uint8_t dfill;
			      const char *hex; } hv[] = {
		{ 20, 0x0b, 0, "Hi There", 0, 0, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7" },
		{ 0, 0, 0, "what do ya want for nothing?", 0, 0,
		  "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843" },
		{ 20, 0xaa, 0, NULL, 50, 0xdd, "773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe" },
		{ 25, 0, 1, NULL, 50, 0xcd, "82558a389a443c0ea4cc819899f2083a85f0faa3e578f8077a2e3ff46729665b" },
		{ 131, 0xaa, 0, "Test Using Larger Than Block-Size Key - Hash Key First", 0, 0,
		  "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54" },
		{ 131, 0xaa, 0, "This is a test using a larger than block-size key and a larger than block-size data. The "
		  "key needs to be hashed before being used by the HMAC algorithm.", 0, 0,
		  "9b09ffa71b942fcb27635fbcd5b0e944bfdc63644f0713938a7f51535c3a35e2" },
	};
	uint8_t out[32], *buf = malloc(1000000), key[131], data[64];

	CHECK(buf, "malloc");
	for (size_t i = 0; i < sizeof(sv) / sizeof(sv[0]); i++) {
		size_t n = sv[i].msg ? strlen(sv[i].msg) : sv[i].n;

		if (sv[i].msg)
			memcpy(buf, sv[i].msg, n);
		else
			memset(buf, sv[i].c, n);
		rcm_sha256(buf, n, out);
		CHECK(hex_eq(out, 32, sv[i].hex), "SHA-256 of %zu bytes", n);
		/* the same, fed in pieces of 1, 63 and 65 bytes */
		for (size_t step = 1; step <= 65 && n <= 200; step += 62) {
			struct rcm_sha256 c;

			rcm_sha256_init(&c);
			for (size_t at = 0; at < n; at += step)
				rcm_sha256_update(&c, buf + at, n - at < step ? n - at : step);
			rcm_sha256_final(&c, out);
			CHECK(hex_eq(out, 32, sv[i].hex), "SHA-256 of %zu bytes in pieces of %zu", n, step);
		}
	}
	for (size_t i = 0; i < sizeof(hv) / sizeof(hv[0]); i++) {
		size_t klen = hv[i].klen ? hv[i].klen : 4, dlen = hv[i].data ? strlen(hv[i].data) : hv[i].dlen;
		const void *part[1];
		size_t plen[1];

		for (size_t k = 0; k < klen; k++)
			key[k] = hv[i].kseq ? (uint8_t)(k + 1) : hv[i].kfill;
		if (!hv[i].klen)
			memcpy(key, "Jefe", 4);
		if (!hv[i].data)
			memset(data, hv[i].dfill, dlen);
		part[0] = hv[i].data ? (const void *)hv[i].data : data;
		plen[0] = dlen;
		rcm_hmac_sha256(key, klen, part, plen, 1, out);
		CHECK(hex_eq(out, 32, hv[i].hex), "HMAC-SHA256, RFC 4231 case %zu", i < 4 ? i + 1 : i + 2);
	}
	CHECK(rcm_equal((const uint8_t *)"abcd", (const uint8_t *)"abcd", 4) &&
	      !rcm_equal((const uint8_t *)"abcd", (const uint8_t *)"abce", 4), "rcm_equal");
	free(buf);
}

/* A peer of the protocol that holds the cable's key, written from rcm_wire.h alone: it computes its tag, checks the
 * listener's proof, and may send its HELLO one byte at a time (a slow sender within the step's 2 s). wrong: a tag
 * of the wrong key. Returns the HELLO_REPLY's status, or -1 when the listener closed with no word. */
static int raw_handshake_fd(int slow, int wrong, int *status);

static int raw_handshake(int slow, int wrong)
{
	int status, s = raw_handshake_fd(slow, wrong, &status);

	if (s >= 0)
		close(s);
	return status;
}

/* the same, the connection left open after the answer (the listener then waits for a REQ): its descriptor, or -1
 * when the listener closed with no word; the answer's status in *status (-1: none) */
/* this fabric's cable key, as rcm_sys_engine.c makes it */
static void cm_sim_key(char *key, size_t n)
{
	int nd = 0;
	struct ibv_device **list = ibv_get_device_list(&nd);
	struct ibv_context *ctx;
	union ibv_gid g;

	CHECK(list && nd == 1, "devices");
	ctx = ibv_open_device(list[0]);
	CHECK(ctx && !ibv_query_gid(ctx, 1, 0, &g), "GID 0");
	snprintf(key, n, "rdmany-sim:%u", g.raw[14]);
	ibv_close_device(ctx);
	ibv_free_device_list(list);
}

static int raw_handshake_fd(int slow, int wrong, int *status)
{
	char key[64];
	uint8_t p[RCM_PAYLOAD_MAX], ns[RCM_NONCE], nc[RCM_NONCE], tag[RCM_TAG], proof[RCM_TAG], hello[64];
	struct rcm_buf b = { hello, 0, sizeof(hello), 0 };
	uint32_t len;
	int s, t;

	cm_sim_key(key, sizeof(key));
	s = cm_raw_connect();
	CHECK(raw_frame(s, 2000, p, sizeof(p), &len) == RCM_MSG_CHALLENGE && len == RCM_NONCE, "no CHALLENGE");
	memcpy(ns, p, RCM_NONCE);
	memset(nc, 0x5a, RCM_NONCE);
	rcm_hello_tag(wrong ? "rdmany-sim:255" : key, ns, nc, (uint8_t)g_port, RCM_PS_TCP, (uint16_t)cm_port(), tag);
	rcm_put16(&b, RCM_PS_TCP);
	rcm_put16(&b, (uint16_t)cm_port());
	rcm_put32(&b, 0);
	rcm_put(&b, nc, RCM_NONCE);
	rcm_put8(&b, 1);
	rcm_put(&b, tag, RCM_TAG);
	rcm_put8(&b, (uint8_t)g_port);
	rcm_put8(&b, 0);
	CHECK(!b.bad, "HELLO built");
	if (!slow) {
		raw_send(s, RCM_MSG_HELLO, hello, (uint32_t)b.len);
	} else {
		uint8_t f[RCM_FRAME_HDR + 64];

		rcm_frame(f, RCM_MSG_HELLO, (uint32_t)b.len);
		memcpy(f + RCM_FRAME_HDR, hello, b.len);
		for (size_t i = 0; i < RCM_FRAME_HDR + b.len; i++) {
			CHECK(write(s, f + i, 1) == 1, "slow write");
			nap_ms(10);
		}
	}
	t = raw_frame(s, 3000, p, sizeof(p), &len);
	if (t < 0) {
		close(s);
		*status = -1;
		return -1;
	}
	CHECK(t == RCM_MSG_HELLO_REPLY && len == RCM_REPLY_LEN, "answer of type %d, %u bytes", t, len);
	rcm_reply_proof(key, ns, nc, p[2], p[1], proof);
	CHECK(p[0] || (p[1] == 0 && p[2] == 1 && rcm_equal(proof, p + 7, RCM_TAG)),
	      "the listener's answer: cable %u, end %u, proof %s", p[1], p[2], rcm_equal(proof, p + 7, RCM_TAG) ? "holds" :
	      "does not hold");
	*status = p[0];
	return s;
}

static void sc_cm_handshake_b(void)
{
	oob_get("cm-listening", 10000);
	CHECK(raw_handshake(0, 0) == 0, "a holder of the key was not answered");
	CHECK(raw_handshake(1, 0) == 0, "a slow holder of the key (a byte every 10 ms) was not answered");
	/* failures look alike: a tag of another key gets what a frame not understood gets, the connection closed
	 * with no word */
	CHECK(raw_handshake(0, 1) == -1, "a tag of another key was answered");
	sc_cm_designated_b();	/* and the listener serves on */
}

/* An end of another version (1): HELLO_REPLY with reason 31, then the end */
static void sc_cm_version_b(void)
{
	uint8_t p[RCM_PAYLOAD_MAX], f[RCM_FRAME_HDR + 8] = { 0 };
	uint32_t len;
	int s;

	oob_get("cm-listening", 10000);
	s = cm_raw_connect();
	CHECK(raw_frame(s, 2000, p, sizeof(p), &len) == RCM_MSG_CHALLENGE, "no CHALLENGE");
	rcm_frame(f, RCM_MSG_HELLO, 8);
	f[4] = 1;	/* version 1 */
	CHECK(write(s, f, sizeof(f)) == (ssize_t)sizeof(f), "write");
	CHECK(raw_frame(s, 2000, p, sizeof(p), &len) == RCM_MSG_HELLO_REPLY && p[0] == RCM_REJ_CLASS_VERSION,
	      "no answer with reason 31");
	CHECK(cm_raw_closed(s, 2000), "the connection was not closed");
	close(s);
	sc_cm_designated_b();
}

/* RDMANY_CM_PEERS (here 127.0.0.2 at both ends): a listener closes a connection from a source it does not name
 * before saying a word, so the client's probe falls back on its one device and its connection ends UNREACHABLE
 * (-ECONNRESET). */
static void sc_cm_peers_a(void)
{
	int fd = cm_open();
	uint32_t l = cm_create(fd, 1, RCM_PS_TCP, IBV_QPT_RC);
	struct pollfd p = { .fd = fd, .events = POLLIN };

	cm_bind(fd, l, "127.0.0.1", cm_port());
	cm_listen(fd, l, 4);
	oob_put("cm-listening", 1);
	oob_get("cm-done", 10000);
	CHECK(poll(&p, 1, 0) == 0, "a request from a source RDMANY_CM_PEERS does not name reached the application");
	cm_destroy(fd, l);
	rdmany_ucma_close(fd);
}

static void sc_cm_peers_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_create(fd, 2, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	oob_get("cm-listening", 10000);
	cm_resolve(fd, id, "127.0.0.1", cm_port(), 1000);
	cm_event(fd, RCM_EV_ADDR_RESOLVED, 5000, &ev);
	cm_route(fd, id);
	cm_event(fd, RCM_EV_ROUTE_RESOLVED, 5000, &ev);
	cm_connect(fd, id, 0x123, 3, 0);
	cm_event(fd, RCM_EV_UNREACHABLE, 5000, &ev);
	CHECK((int)ev.status == -ECONNRESET, "status %d, not -ECONNRESET", (int)ev.status);
	oob_put("cm-done", 1);
	cm_destroy(fd, id);
	rdmany_ucma_close(fd);
}

/* ---- the parser (the protection review's F5): each frame below ends its connection, the listener goes on ---- */

static void raw_bytes(int s, const void *p, size_t n)
{
	CHECK(write(s, p, n) == (ssize_t)n, "raw write");
}

/* a connection, its CHALLENGE read; what fn sends; then the listener must close it within 3 s */
static void parser_case(const char *what, void (*fn)(int s))
{
	uint8_t p[RCM_PAYLOAD_MAX];
	uint32_t len;
	int s = cm_raw_connect();

	CHECK(raw_frame(s, 2000, p, sizeof(p), &len) == RCM_MSG_CHALLENGE, "%s: no CHALLENGE", what);
	fn(s);
	CHECK(cm_raw_closed(s, 3000), "%s: the listener did not close the connection", what);
	close(s);
}

static void pc_header_cut(int s)
{
	uint8_t f[RCM_FRAME_HDR];

	rcm_frame(f, RCM_MSG_HELLO, 40);
	raw_bytes(s, f, 8);			/* half a header, then the end */
	shutdown(s, SHUT_WR);
}

static void pc_payload_cut(int s)
{
	uint8_t f[RCM_FRAME_HDR + 10] = { 0 };

	rcm_frame(f, RCM_MSG_HELLO, 50);
	raw_bytes(s, f, sizeof(f));		/* 10 of the 50 bytes announced, then the end */
	shutdown(s, SHUT_WR);
}

static void pc_too_long(int s)
{
	uint8_t f[RCM_FRAME_HDR];

	rcm_frame(f, RCM_MSG_HELLO, RCM_PAYLOAD_MAX + 1);
	raw_bytes(s, f, sizeof(f));
}

static void pc_type0(int s)
{
	uint8_t f[RCM_FRAME_HDR];

	rcm_frame(f, 0, 0);
	raw_bytes(s, f, sizeof(f));
}

static void pc_type_last(int s)
{
	uint8_t f[RCM_FRAME_HDR];

	rcm_frame(f, RCM_MSG_LAST + 1, 0);
	raw_bytes(s, f, sizeof(f));
}

static void pc_req_first(int s)
{
	uint8_t z[64] = { 0 };

	raw_send(s, RCM_MSG_REQ, z, sizeof(z));	/* a REQ before any HELLO */
}

static void pc_rtu_first(int s)
{
	uint8_t z[8] = { 0 };

	raw_send(s, RCM_MSG_RTU, z, sizeof(z));
}

static void pc_hello_nine(int s)
{
	uint8_t h[4 + 4 + RCM_NONCE + 1] = { 0 };

	h[sizeof(h) - 1] = RCM_MAX_KEYS + 1;	/* nine cables */
	raw_send(s, RCM_MSG_HELLO, h, sizeof(h));
}

static void pc_hello_short(int s)
{
	uint8_t h[4 + 4 + RCM_NONCE + 1 + RCM_TAG + 2] = { 0 };

	h[4 + 4 + RCM_NONCE] = 2;		/* two cables announced, one given */
	raw_send(s, RCM_MSG_HELLO, h, sizeof(h));
}

static void parser_req_after_hello(const char *what, unsigned int qpt, unsigned int pd)
{
	uint8_t r[RCM_PAYLOAD_MAX] = { 0 };
	struct rcm_buf b = { r, 0, sizeof(r), 0 };
	int status, s = raw_handshake_fd(0, 0, &status);

	CHECK(s >= 0 && status == 0, "%s: no handshake", what);
	rcm_put32(&b, 77);
	rcm_put16(&b, RCM_PS_TCP);
	rcm_put8(&b, (uint8_t)qpt);
	rcm_put8(&b, 0);
	rcm_put32(&b, 0x123);
	rcm_put32(&b, 1);
	for (int i = 0; i < 5; i++)
		rcm_put8(&b, 0);
	b.len += 2 * 18 + RCM_NGID * 16 + 3;	/* two addresses, the GIDs, LID and MTU: zeros */
	rcm_put8(&b, (uint8_t)pd);
	b.len += pd;
	raw_send(s, RCM_MSG_REQ, r, (uint32_t)b.len);
	CHECK(cm_raw_closed(s, 3000), "%s: the listener did not close the connection", what);
	close(s);
}

static void sc_cm_parser_b(void)
{
	oob_get("cm-listening", 10000);
	parser_case("half a header, then the end", pc_header_cut);
	parser_case("a payload cut short, then the end", pc_payload_cut);
	parser_case("a length of 1,025", pc_too_long);
	parser_case("type 0", pc_type0);
	parser_case("a type past the last", pc_type_last);
	parser_case("a REQ before HELLO", pc_req_first);
	parser_case("an RTU before HELLO", pc_rtu_first);
	parser_case("a HELLO of nine cables", pc_hello_nine);
	parser_case("a HELLO shorter than it says", pc_hello_short);
	parser_req_after_hello("a REQ with 57 bytes of private data (56 at most)", IBV_QPT_RC, 57);
	parser_req_after_hello("a REQ of queue pair type 5", 5, 0);
	{
		/* a HELLO where a REQ is expected */
		int status, s = raw_handshake_fd(0, 0, &status);
		uint8_t h[4 + 4 + RCM_NONCE + 1] = { 0 };

		CHECK(s >= 0 && status == 0, "no handshake");
		raw_send(s, RCM_MSG_HELLO, h, sizeof(h));
		CHECK(cm_raw_closed(s, 3000), "a second HELLO: the listener did not close the connection");
		close(s);
	}
	sc_cm_designated_b();	/* the listener served on through all of them */
}

/*
 * cm-masks: what comes from the wire reaches the program at its field's width (the review's F6). The kernel's CM
 * carries retry and RNR retry counts in three bits, flow control and SRQ in one. A REQ and a REP whose fields are
 * all 0xFF must give 7 and 1 in the events, never 255, which a provider's modify_qp refuses at RTS.
 */
static void sc_cm_masks_a(void)
{
	int fd = cm_open();
	uint32_t l = cm_create(fd, 1, RCM_PS_TCP, IBV_QPT_RC), id;
	struct rcm_event_resp ev;
	const struct rcm_conn_param *c = &ev.param.conn;

	cm_bind(fd, l, NULL, cm_port());
	cm_listen(fd, l, 4);
	oob_put("cm-listening", 1);
	cm_event(fd, RCM_EV_CONNECT_REQUEST, 10000, &ev);
	CHECK(c->retry_count == 7 && c->rnr_retry_count == 7 && c->flow_control == 1 && c->srq == 1,
	      "a REQ's fields of 0xFF reach the program as retry %u, RNR retry %u, flow control %u, SRQ %u",
	      c->retry_count, c->rnr_retry_count, c->flow_control, c->srq);
	cm_reject(fd, ev.id, 0, 0);
	cm_destroy(fd, ev.id);
	cm_destroy(fd, l);
	oob_put("cm-unlistened", 1);
	/* the other way: this end connects, and the peer's REP carries the same */
	oob_get("cm-raw-listening", 10000);
	id = cm_create(fd, 2, RCM_PS_TCP, IBV_QPT_RC);
	cm_resolve(fd, id, "127.0.0.1", cm_port(), 2000);
	cm_event(fd, RCM_EV_ADDR_RESOLVED, 5000, &ev);
	cm_route(fd, id);
	cm_event(fd, RCM_EV_ROUTE_RESOLVED, 5000, &ev);
	cm_connect(fd, id, 0x456, 3, 0);
	cm_event(fd, RCM_EV_CONNECT_RESPONSE, 10000, &ev);
	CHECK(c->rnr_retry_count == 7 && c->flow_control == 1 && c->srq == 1,
	      "a REP's fields of 0xFF reach the program as RNR retry %u, flow control %u, SRQ %u",
	      c->rnr_retry_count, c->flow_control, c->srq);
	cm_destroy(fd, id);
	oob_put("cm-done", 1);
	rdmany_ucma_close(fd);
}

/* a REQ of fields 0xFF after a handshake; the listener's answer must be the REJ its program sends */
static void masks_req(void)
{
	uint8_t r[RCM_PAYLOAD_MAX] = { 0 }, p[RCM_PAYLOAD_MAX];
	struct rcm_buf b = { r, 0, sizeof(r), 0 };
	uint32_t len;
	int status, s = raw_handshake_fd(0, 0, &status), t;

	CHECK(s >= 0 && status == 0, "no handshake");
	rcm_put32(&b, 77);
	rcm_put16(&b, RCM_PS_TCP);
	rcm_put8(&b, IBV_QPT_RC);
	rcm_put8(&b, 0xFF);			/* SRQ */
	rcm_put32(&b, 0x123);
	rcm_put32(&b, 1);
	rcm_put8(&b, 0);			/* responder resources */
	rcm_put8(&b, 0);			/* initiator depth */
	rcm_put8(&b, 0xFF);			/* flow control */
	rcm_put8(&b, 0xFF);			/* retry count */
	rcm_put8(&b, 0xFF);			/* RNR retry count */
	b.len += 2 * 18 + RCM_NGID * 16 + 3;	/* two addresses, the GIDs, LID and MTU: zeros */
	rcm_put8(&b, 0);			/* no private data */
	CHECK(!b.bad, "REQ built");
	raw_send(s, RCM_MSG_REQ, r, (uint32_t)b.len);
	t = raw_frame(s, 5000, p, sizeof(p), &len);
	CHECK(t == RCM_MSG_REJ, "the listener's answer to the REQ: type %d, not a REJ", t);
	close(s);
}

static void sc_cm_masks_b(void)
{
	char key[64];
	int l, answered = 0;
	uint64_t end;

	oob_get("cm-listening", 10000);
	masks_req();
	/* a listener written from rcm_wire.h: it holds the key, answers the probe and the connection, and sends a REP
	 * of fields 0xFF */
	cm_sim_key(key, sizeof(key));
	oob_get("cm-unlistened", 10000);
	l = raw_listen(cm_port());
	oob_put("cm-raw-listening", 1);
	end = now_ms() + 10000;
	while (!answered && now_ms() < end) {
		struct pollfd q = { .fd = l, .events = POLLIN };
		uint8_t p[RCM_PAYLOAD_MAX], ns[RCM_NONCE], r[RCM_REPLY_LEN] = { 0 }, rep[64];
		struct rcm_buf in, out = { rep, 0, sizeof(rep), 0 };
		uint32_t len;
		int c, t;

		if (poll(&q, 1, 100) != 1)
			continue;
		c = accept(l, NULL, NULL);
		CHECK(c >= 0, "accept: %s", strerror(errno));
		memset(ns, 0x3c, RCM_NONCE);
		raw_send(c, RCM_MSG_CHALLENGE, ns, RCM_NONCE);
		/* HELLO: port space, port, features, nonce_c (at 8), the count (at 24), then tag, end, index each */
		t = raw_frame(c, 2000, p, sizeof(p), &len);
		CHECK(t == RCM_MSG_HELLO && len >= 43 && p[24] >= 1, "the client's HELLO: type %d, %u bytes", t, len);
		r[1] = p[42];				/* the client's number for its cable */
		r[2] = (uint8_t)g_port;			/* this end */
		rcm_reply_proof(key, ns, p + 8, r[2], r[1], r + 7);
		r[RCM_REPLY_LEN - 1] = IBV_MTU_4096;
		raw_send(c, RCM_MSG_HELLO_REPLY, r, sizeof(r));
		t = raw_frame(c, 3000, p, sizeof(p), &len);
		if (t == RCM_MSG_REQ) {
			in = (struct rcm_buf){ p, 0, len, 0 };
			rcm_put32(&out, 99);			/* this end's identifier */
			rcm_put32(&out, rcm_get32(&in));	/* the client's */
			rcm_put32(&out, 0x789);			/* queue pair */
			rcm_put32(&out, 5);			/* sequence number */
			rcm_put8(&out, 0);			/* responder resources */
			rcm_put8(&out, 0);			/* initiator depth */
			rcm_put8(&out, 0xFF);			/* flow control */
			rcm_put8(&out, 0xFF);			/* RNR retry count */
			rcm_put8(&out, 0xFF);			/* SRQ */
			rcm_put8(&out, 0);			/* no private data */
			CHECK(!in.bad && !out.bad, "REP built");
			raw_send(c, RCM_MSG_REP, rep, (uint32_t)out.len);
			CHECK(cm_raw_closed(c, 10000), "the client did not end the connection");
			answered = 1;
		}
		close(c);			/* the probe's connection ends at its answer */
	}
	CHECK(answered, "no connection reached its REQ");
	oob_get("cm-done", 10000);
	close(l);
}

/*
 * Two active cables and nothing that tells which leads to the destination (no listener there, no designated
 * address): the resolution ends ADDR_ERROR (-ENODEV), and the manager's line names the cables and what settles it.
 * Then the same with RDMANY_CM_DEVICES naming one of them: it resolves. A process holds two ports of the
 * simulation, as each process of the Mac check holds both ends of its simulated cable.
 */
static void cm_hold_ports(const char *ports)
{
	char v[300];

	snprintf(v, sizeof(v), "%s:%s", g_dir, ports);
	setenv("RDMANY_SIM", v, 1);
}

static void sc_cm_nocable_a(void)
{
	char said[4096];
	int fd, p[2], saved;
	ssize_t n;
	uint32_t id;
	struct rcm_event_resp ev;

	cm_hold_ports("1,2");
	unsetenv("RDMANY_CM_DEVICES");
	fd = cm_open();
	id = cm_create(fd, 1, RCM_PS_TCP, IBV_QPT_RC);
	/* the manager's lines, from stderr while the address is resolved */
	CHECK(!pipe(p), "pipe");
	fflush(stderr);
	saved = dup(2);
	CHECK(saved >= 0 && dup2(p[1], 2) == 2, "stderr to a pipe");
	close(p[1]);
	cm_resolve(fd, id, "127.0.0.1", cm_port(), 300);
	cm_event(fd, RCM_EV_ADDR_ERROR, 5000, &ev);
	fflush(stderr);
	dup2(saved, 2);
	close(saved);
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	n = read(p[0], said, sizeof(said) - 1);
	close(p[0]);
	said[n > 0 ? n : 0] = '\0';
	fputs(said, stderr);
	CHECK((int)ev.status == -ENODEV, "status %d, not -ENODEV", (int)ev.status);
	CHECK(strstr(said, "2 active cables"), "the line does not count the cables: '%s'", said);
	CHECK(strstr(said, "rdmany0") && strstr(said, "rdmany1"), "the line does not name the cables: '%s'", said);
	CHECK(strstr(said, "RDMANY_CM_DEVICES="), "the line does not name RDMANY_CM_DEVICES: '%s'", said);
	CHECK(strstr(said, "designated"), "the line does not name a designated address: '%s'", said);
	cm_destroy(fd, id);
	rdmany_ucma_close(fd);
	oob_put("cm-a-done", 1);
}

static void sc_cm_nocable_b(void)
{
	int fd;
	uint32_t id;
	struct rcm_event_resp ev;

	oob_get("cm-a-done", 10000);
	cm_hold_ports("3,82");
	setenv("RDMANY_CM_DEVICES", "rdmany1", 1);
	fd = cm_open();
	id = cm_create(fd, 2, RCM_PS_TCP, IBV_QPT_RC);
	cm_resolve(fd, id, "127.0.0.1", cm_port(), 300);
	cm_event(fd, RCM_EV_ADDR_RESOLVED, 5000, &ev);
	cm_destroy(fd, id);
	rdmany_ucma_close(fd);
}

/*
 * RDMANY_CM_DEVICES that selects none of this project's devices here (rcm.c, devs_init): the manager says so in one
 * line, once per process, naming the devices asked for, this project's devices that are here, and the names that
 * change under a user (a Mac's UUID-map names at a restart, a Linux device's name at a module reload). Not for each
 * name it lacks: a list that names one device here and others elsewhere says nothing.
 *   cm-devices-line-absent   RDMANY_CM_DEVICES names two absent devices: three opens, each refused (ENODEV), and
 *                            the line once; the row runs under RDMANY_QUIET=1 too, which does not silence it
 *   cm-devices-line-present  RDMANY_CM_DEVICES names an absent device and the one here: the open succeeds, no line
 * cm-devices-line-absent-must-fail: RDMANY_TEST_CM_NO_DEVICES_LINE=1 (testing builds only) takes the line away.
 */
#define CM_DEVLINE "names no device of this project's that is here"

/* what the manager writes on stderr while `opens` event channels are opened (each closed when one is made): the text
 * in said, the opens that succeeded in *made */
static void cm_devline_opens(int opens, char *said, size_t len, int *made)
{
	int p[2], saved;
	ssize_t n;

	cm_env();
	*made = 0;
	CHECK(!pipe(p), "pipe");
	fflush(stderr);
	saved = dup(2);
	CHECK(saved >= 0 && dup2(p[1], 2) == 2, "stderr to a pipe");
	close(p[1]);
	for (int i = 0; i < opens; i++) {
		int fd = rdmany_ucma_open();

		if (fd >= 0) {
			(*made)++;
			rdmany_ucma_close(fd);
		}
	}
	fflush(stderr);
	dup2(saved, 2);
	close(saved);
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	n = read(p[0], said, len - 1);
	close(p[0]);
	said[n > 0 ? n : 0] = '\0';
	fputs(said, stderr);
}

static void sc_cm_devline_absent(void)
{
	char said[8192], dev[64], want[160];
	const char *s = said;
	int made, times = 0;

	cm_devline_opens(3, said, sizeof(said), &made);
	CHECK(made == 0, "%d of 3 opens made an event channel with RDMANY_CM_DEVICES=%s", made,
	      getenv("RDMANY_CM_DEVICES"));
	while ((s = strstr(s, CM_DEVLINE))) {
		times++;
		s += strlen(CM_DEVLINE);
	}
	CHECK(times == 1, "the line that RDMANY_CM_DEVICES selects no device was printed %d times, once expected: '%s'",
	      times, said);
	snprintf(want, sizeof(want), "RDMANY_CM_DEVICES=%s %s", getenv("RDMANY_CM_DEVICES"), CM_DEVLINE);
	CHECK(strstr(said, want), "the line does not name the devices asked for (\"%s\"): '%s'", want, said);
	/* this process's device, as the library names it */
	{
		struct ibv_device **list = ibv_get_device_list(NULL);

		CHECK(list && list[0], "no device in this process");
		snprintf(dev, sizeof(dev), "%s", ibv_get_device_name(list[0]));
		ibv_free_device_list(list);
	}
	snprintf(want, sizeof(want), "this project's devices here: %s", dev);
	CHECK(strstr(said, want), "the line does not name the devices here (\"%s\"): '%s'", want, said);
	CHECK(strstr(said, "a Mac's UUID-map names (RDMANY_DEVICE_NAMES) change at a restart; a module reload may rename "
			   "a Linux device"), "the line does not say which names change: '%s'", said);
}

static void sc_cm_devline_present(void)
{
	char said[8192];
	int made;

	cm_devline_opens(1, said, sizeof(said), &made);
	CHECK(made == 1, "no event channel with RDMANY_CM_DEVICES=%s: '%s'", getenv("RDMANY_CM_DEVICES"), said);
	CHECK(!strstr(said, CM_DEVLINE), "a line with RDMANY_CM_DEVICES=%s, which names a device that is here: '%s'",
	      getenv("RDMANY_CM_DEVICES"), said);
}

/*
 * An event signalled while its identifier is destroyed by another thread. rping's client: its cm_thread polls the
 * event channel and an eventfd; it saw the channel readable (the peer's DREP had come: DISCONNECTED) and was on its
 * way to GET_EVENT when its main thread, done with the connection, destroyed the identifier, then wrote the eventfd
 * and joined cm_thread. The kernel's manager drops an identifier's undelivered events at its destroy, and this
 * manager did the same: GET_EVENT then found nothing and waited for ever on a blocking channel (failure 3 of the Mac
 * check's connection-manager step, 2026-12-01). With the destroy's grace (rcm.c, destroy_grace;
 * RDMANY_CM_DESTROY_GRACE, on by default on macOS only, 2 ms) the destroy waits a little for a taker on its way, on a
 * blocking channel only. The scenarios turn it on and give it 100 ms (RCM_TEST_DESTROY_GRACE_US, testing builds),
 * room for a loaded host, unless they test the setting or the default:
 *   cm-destroy-signalled  the event thread takes 1 ms between the readable descriptor and its GET_EVENT, the main
 *                         thread destroys at once: the event thread gets DISCONNECTED, the destroy counts it as
 *                         reported (four events: ADDR_RESOLVED, ROUTE_RESOLVED, CONNECT_RESPONSE, DISCONNECTED), and
 *                         returns as soon as it is taken (well under the bound: GET_EVENT wakes it)
 *   cm-destroy-unread     nobody takes it: the destroy drops it within its bound (well under a second), says
 *                         three events, and leaves the descriptor not readable
 *   cm-destroy-nonblock   the same taker as cm-destroy-signalled on a non-blocking channel: no wait, the event is
 *                         dropped (three events reported) and the taker's GET_EVENT answers EAGAIN
 *   cm-destroy-late-taker an event thread later than the bound (200 ms), whose handler needs a lock the destroying
 *                         thread holds while it waits, as librdmacm's rdma_destroy_id does, for the acknowledgement of
 *                         every event the destroy reported: the destroy does not count that event, and drops it as
 *                         the kernel does. (A taker within the bound is counted, and such a program then waits for
 *                         ever: the hazard of section 25, which RDMANY_CM_DESTROY_GRACE=0 avoids.)
 *   cm-destroy-off        RDMANY_CM_DESTROY_GRACE=0: the taker of cm-destroy-signalled is not waited for (three
 *                         events reported); its GET_EVENT then waits, as with the kernel, until the channel's close
 *   cm-destroy-default    the system's default: on Linux no grace (as cm-destroy-off, with no setting); on macOS a
 *                         fresh event nobody takes costs the destroy no more than its 2 ms bound, with some slack
 */
struct cm_taker {
	int fd;
	int seen, done, err;
	long late_ms;			/* from the readable descriptor to its GET_EVENT */
	pthread_mutex_t *handler_lock;	/* taken by the "handler" before it acknowledges (NULL: none) */
	int acked;
	struct rcm_event_resp ev;
};

static void *cm_taker_run(void *arg)
{
	struct cm_taker *t = arg;
	struct pollfd p = { .fd = t->fd, .events = POLLIN };
	struct rcm_get_event g = { 0 };

	if (poll(&p, 1, 10000) != 1) {
		t->err = ETIMEDOUT;
		__atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
		return NULL;
	}
	__atomic_store_n(&t->seen, 1, __ATOMIC_RELEASE);
	nap_ms(t->late_ms);	/* on its way: a woken thread's turn, librdmacm's own steps */
	g.response = (uintptr_t)&t->ev;
	g.out = sizeof(t->ev);
	g.cmd = RCM_CMD_GET_EVENT;
	g.in = sizeof(g) - sizeof(struct rcm_hdr);
	if (rdmany_ucma_write(t->fd, &g, sizeof(g)) != sizeof(g))
		t->err = errno;
	else if (t->handler_lock) {	/* the application's handler, then its acknowledgement */
		pthread_mutex_lock(t->handler_lock);
		__atomic_store_n(&t->acked, 1, __ATOMIC_RELEASE);
		pthread_mutex_unlock(t->handler_lock);
	}
	__atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
	return NULL;
}

/* the passive side: a connection made with numbers for queue pairs, ended by the peer (its DREP), kept until the
 * peer's checks are done */
static void sc_cm_destroy_a(void)
{
	int fd = cm_open();
	uint32_t l = cm_create(fd, 1, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	cm_bind(fd, l, "127.0.0.1", cm_port());
	cm_listen(fd, l, 4);
	oob_put("cm-listening", 1);
	cm_event(fd, RCM_EV_CONNECT_REQUEST, 10000, &ev);
	cm_accept(fd, ev.id, 7, 0x456, 9, 0);
	cm_event(fd, RCM_EV_ESTABLISHED, 10000, &ev);
	cm_event(fd, RCM_EV_DISCONNECTED, 10000, &ev);
	cm_disconnect(fd, ev.id);	/* the DREP */
	oob_get("cm-done", 15000);
	cm_destroy(fd, ev.id);
	cm_destroy(fd, l);
	rdmany_ucma_close(fd);
}

/* the active side up to its DREQ: the identifier, connected and being disconnected */
static uint32_t cm_destroy_connect(int fd)
{
	uint32_t id = cm_create(fd, 2, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	oob_get("cm-listening", 10000);
	cm_resolve(fd, id, "127.0.0.1", cm_port(), 1000);
	cm_event(fd, RCM_EV_ADDR_RESOLVED, 5000, &ev);
	cm_route(fd, id);
	cm_event(fd, RCM_EV_ROUTE_RESOLVED, 5000, &ev);
	cm_connect(fd, id, 0x123, 3, 0);
	cm_event(fd, RCM_EV_CONNECT_RESPONSE, 10000, &ev);
	cm_accept(fd, id, 0, 0, 0, 0);	/* the RTU */
	return id;
}

static void sc_cm_destroy_signalled_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_destroy_connect(fd), reported;
	struct cm_taker t = { .fd = fd, .late_ms = 1 };
	pthread_t th;
	uint64_t end;

	uint64_t t0, dt;

	CHECK(!pthread_create(&th, NULL, cm_taker_run, &t), "thread");
	cm_disconnect(fd, id);	/* the DREQ; the peer's DREP brings DISCONNECTED */
	end = now_ms() + 10000;
	while (!__atomic_load_n(&t.seen, __ATOMIC_ACQUIRE) && !__atomic_load_n(&t.done, __ATOMIC_ACQUIRE))
		CHECK(now_ms() < end, "the event channel never became readable");
	t0 = now_ms();
	reported = cm_destroy(fd, id);
	dt = now_ms() - t0;
	end = now_ms() + 2000;
	while (!__atomic_load_n(&t.done, __ATOMIC_ACQUIRE))
		CHECK(now_ms() < end, "the event thread still waits in GET_EVENT 2 s after the destroy: the destroy took "
		      "the event whose signal it had seen, and the channel stays empty");
	pthread_join(th, NULL);
	CHECK(!t.err, "the event thread's GET_EVENT: %s", strerror(t.err));
	CHECK(t.ev.event == RCM_EV_DISCONNECTED && t.ev.id == id, "the event thread got event %u of %u, not DISCONNECTED",
	      t.ev.event, t.ev.id);
	CHECK(reported == 4, "the destroy reported %u events, not 4 (DISCONNECTED taken during it is reported)", reported);
	CHECK(dt < 50, "the destroy took %llu ms: it did not end when its event was taken (the bound is 100 ms here)",
	      (unsigned long long)dt);
	oob_put("cm-done", 1);
	rdmany_ucma_close(fd);
}

static void sc_cm_destroy_unread_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_destroy_connect(fd), reported;
	struct pollfd p = { .fd = fd, .events = POLLIN };
	uint64_t t0;

	cm_disconnect(fd, id);
	CHECK(poll(&p, 1, 10000) == 1, "DISCONNECTED never signalled");
	t0 = now_ms();
	reported = cm_destroy(fd, id);
	CHECK(now_ms() - t0 < 500, "the destroy took %llu ms with an event nobody takes",
	      (unsigned long long)(now_ms() - t0));
	CHECK(reported == 3, "the destroy reported %u events, not 3 (DISCONNECTED was never taken)", reported);
	CHECK(poll(&p, 1, 0) == 0, "the descriptor stays readable for an event that was dropped");
	oob_put("cm-done", 1);
	rdmany_ucma_close(fd);
}

static void sc_cm_destroy_nonblock_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_destroy_connect(fd), reported;
	struct cm_taker t = { .fd = fd, .late_ms = 1 };
	pthread_t th;
	uint64_t end;

	CHECK(!fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK), "O_NONBLOCK");
	CHECK(!pthread_create(&th, NULL, cm_taker_run, &t), "thread");
	cm_disconnect(fd, id);
	end = now_ms() + 10000;
	while (!__atomic_load_n(&t.seen, __ATOMIC_ACQUIRE) && !__atomic_load_n(&t.done, __ATOMIC_ACQUIRE))
		CHECK(now_ms() < end, "the event channel never became readable");
	reported = cm_destroy(fd, id);
	pthread_join(th, NULL);
	CHECK(reported == 3, "the destroy reported %u events on a non-blocking channel, not 3: it waited for a taker",
	      reported);
	CHECK(t.err == EAGAIN, "the taker's GET_EVENT on a non-blocking channel: %s, not EAGAIN (event %u)",
	      t.err ? strerror(t.err) : "an event", t.ev.event);
	oob_put("cm-done", 1);
	rdmany_ucma_close(fd);
}

static void sc_cm_destroy_late_taker_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_destroy_connect(fd), reported;
	pthread_mutex_t app = PTHREAD_MUTEX_INITIALIZER;
	struct cm_taker t = { .fd = fd, .late_ms = 200, .handler_lock = &app };
	pthread_t th;
	uint64_t end;

	CHECK(!pthread_create(&th, NULL, cm_taker_run, &t), "thread");
	cm_disconnect(fd, id);
	end = now_ms() + 10000;
	while (!__atomic_load_n(&t.seen, __ATOMIC_ACQUIRE) && !__atomic_load_n(&t.done, __ATOMIC_ACQUIRE))
		CHECK(now_ms() < end, "the event channel never became readable");
	/* the application destroys while it holds a lock of its own, and, as librdmacm's rdma_destroy_id, waits for the
	 * acknowledgement of every event the destroy reports beyond the three it took itself */
	pthread_mutex_lock(&app);
	reported = cm_destroy(fd, id);
	if (reported > 3) {
		end = now_ms() + 1000;
		while (!__atomic_load_n(&t.acked, __ATOMIC_ACQUIRE) && now_ms() < end)
			nap_ms(1);
		CHECK(__atomic_load_n(&t.acked, __ATOMIC_ACQUIRE), "the destroy reported an event that a thread 200 ms "
		      "late took during it: its handler needs the lock the destroying thread holds, and librdmacm would "
		      "wait for its acknowledgement for ever");
	}
	pthread_mutex_unlock(&app);
	CHECK(reported == 3, "the destroy reported %u events, not 3", reported);
	/* the late taker's GET_EVENT now waits, as with the kernel's manager, also past the channel's close; the
	 * process's end takes the thread */
	nap_ms(100);
	rdmany_ucma_close(fd);
	(void)th;
	oob_put("cm-done", 1);
}

/* a taker 1 ms late that is not waited for (the grace off, or not there): three events reported, and the taker's
 * GET_EVENT waits on, as with the kernel's manager */
static void cm_destroy_not_waited(void)
{
	int fd = cm_open();
	uint32_t id = cm_destroy_connect(fd), reported;
	struct cm_taker t = { .fd = fd, .late_ms = 1 };
	pthread_t th;
	uint64_t end, t0, dt;

	CHECK(!pthread_create(&th, NULL, cm_taker_run, &t), "thread");
	cm_disconnect(fd, id);
	end = now_ms() + 10000;
	while (!__atomic_load_n(&t.seen, __ATOMIC_ACQUIRE) && !__atomic_load_n(&t.done, __ATOMIC_ACQUIRE))
		CHECK(now_ms() < end, "the event channel never became readable");
	t0 = now_ms();
	reported = cm_destroy(fd, id);
	dt = now_ms() - t0;
	CHECK(reported == 3, "the destroy reported %u events, not 3: it waited for the taker", reported);
	CHECK(dt < 50, "the destroy took %llu ms with no grace", (unsigned long long)dt);
	nap_ms(50);
	CHECK(!__atomic_load_n(&t.done, __ATOMIC_ACQUIRE), "the taker got something: %u (%s)", t.ev.event,
	      t.err ? strerror(t.err) : "no error");
	/* its GET_EVENT waits on, as with the kernel's manager, also past the channel's close (cm-chanclose-blocked);
	 * the process's end takes the thread */
	rdmany_ucma_close(fd);
	(void)th;
	oob_put("cm-done", 1);
}

static void sc_cm_destroy_off_b(void)
{
	cm_destroy_not_waited();
}

static void sc_cm_destroy_default_b(void)
{
#ifdef __APPLE__
	/* macOS: on, 2 ms: a fresh event nobody takes costs the destroy at most that, and some slack */
	int fd = cm_open();
	uint32_t id = cm_destroy_connect(fd), reported;
	struct pollfd p = { .fd = fd, .events = POLLIN };
	uint64_t t0, dt;

	CHECK(!getenv("RDMANY_CM_DESTROY_GRACE") && !getenv("RCM_TEST_DESTROY_GRACE_US"), "the default is the one tried");
	cm_disconnect(fd, id);
	CHECK(poll(&p, 1, 10000) == 1, "DISCONNECTED never signalled");
	t0 = now_ms();
	reported = cm_destroy(fd, id);
	dt = now_ms() - t0;
	CHECK(reported == 3, "the destroy reported %u events, not 3", reported);
	CHECK(dt < 2 + 50, "the destroy took %llu ms with a 2 ms grace", (unsigned long long)dt);
	CHECK(poll(&p, 1, 0) == 0, "the descriptor stays readable for an event that was dropped");
	oob_put("cm-done", 1);
	rdmany_ucma_close(fd);
#else
	/* elsewhere: no grace, as with no setting at all */
	CHECK(!getenv("RDMANY_CM_DESTROY_GRACE") && !getenv("RCM_TEST_DESTROY_GRACE_US"), "the default is the one tried");
	cm_destroy_not_waited();
#endif
}

/*
 * An event channel closed while another thread's GET_EVENT waits on it (rdma-core's cmtime: its main thread destroys
 * the channel under its event thread's blocked read, then returns 0). The kernel's ucma ends the channel only when the
 * last write() under way on it returns (a write holds the file; ucma_close is its release): the read goes on waiting,
 * and an event that comes to one of the channel's identifiers meanwhile is given to it. This manager answered the
 * waiting GET_EVENT with EBADF at the close, and cmtime's event thread called exit(1) before main returned 0.
 *   cm-chanclose-blocked  a connection made; a thread waits in GET_EVENT; the channel is closed: its number is given
 *                         back at once, and the GET_EVENT is still waiting 200 ms later; then the peer disconnects,
 *                         and the waiting GET_EVENT gets DISCONNECTED; the channel ends then, its identifier with it,
 *                         so the peer's own DISCONNECTED comes at once, well before its DREQ's one-second deadline
 */
static void sc_cm_chanclose_blocked_a(void)
{
	int fd = cm_open();
	uint32_t l = cm_create(fd, 1, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	cm_bind(fd, l, "127.0.0.1", cm_port());
	cm_listen(fd, l, 4);
	oob_put("cm-listening", 1);
	cm_event(fd, RCM_EV_CONNECT_REQUEST, 10000, &ev);
	cm_accept(fd, ev.id, 7, 0x456, 9, 0);
	cm_event(fd, RCM_EV_ESTABLISHED, 10000, &ev);
	oob_get("cm-closed", 10000);
	{
		uint32_t c = ev.id;
		uint64_t t0 = now_ms(), dt;

		cm_disconnect(fd, c);		/* the DREQ, toward a channel the peer closed */
		cm_event(fd, RCM_EV_DISCONNECTED, 5000, &ev);
		dt = now_ms() - t0;
		CHECK(dt < 500, "DISCONNECTED %llu ms after the DREQ: the peer's closed channel did not end once its waiting "
		      "GET_EVENT returned (the DREQ's deadline is one second)", (unsigned long long)dt);
		ev.id = c;
	}
	oob_put("cm-a-disconnected", 1);	/* the peer process stays until here: its end must not stand for the release */
	oob_get("cm-done", 10000);
	cm_destroy(fd, ev.id);
	cm_destroy(fd, l);
	rdmany_ucma_close(fd);
}

struct cm_waiter {
	int fd, done, err;
	struct rcm_event_resp ev;
};

static void *cm_waiter_run(void *arg)
{
	struct cm_waiter *w = arg;
	struct rcm_get_event g = { 0 };

	g.response = (uintptr_t)&w->ev;
	g.out = sizeof(w->ev);
	g.cmd = RCM_CMD_GET_EVENT;
	g.in = sizeof(g) - sizeof(struct rcm_hdr);
	if (rdmany_ucma_write(w->fd, &g, sizeof(g)) != sizeof(g))
		w->err = errno;
	__atomic_store_n(&w->done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void sc_cm_chanclose_blocked_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_destroy_connect(fd);
	struct cm_waiter w = { .fd = fd };
	pthread_t th;
	uint64_t end;

	CHECK(!pthread_create(&th, NULL, cm_waiter_run, &w), "thread");
	nap_ms(50);	/* the thread waits in GET_EVENT: nothing is queued */
	CHECK(!__atomic_load_n(&w.done, __ATOMIC_ACQUIRE), "GET_EVENT returned with nothing queued: event %u (%s)",
	      w.ev.event, w.err ? strerror(w.err) : "no error");
	CHECK(rdmany_ucma_close(fd) == 0, "the channel's close");
	CHECK(fcntl(fd, F_GETFD) < 0 && errno == EBADF, "the channel's descriptor number %d is still open after its close",
	      fd);
	nap_ms(200);
	CHECK(!__atomic_load_n(&w.done, __ATOMIC_ACQUIRE), "the waiting GET_EVENT ended at the channel's close (%s): the "
	      "kernel's manager lets it wait, and programs are written so (cmtime's event thread exits 1 on an error)",
	      w.err ? strerror(w.err) : "an event");
	oob_put("cm-closed", 1);	/* the peer's DREQ now: its DISCONNECTED goes to the waiting GET_EVENT */
	end = now_ms() + 5000;
	while (!__atomic_load_n(&w.done, __ATOMIC_ACQUIRE))
		CHECK(now_ms() < end, "the DISCONNECTED of a connection of the closed channel never reached its waiting "
		      "GET_EVENT");
	pthread_join(th, NULL);
	CHECK(!w.err && w.ev.event == RCM_EV_DISCONNECTED && w.ev.id == id, "the waiting GET_EVENT got %s, event %u of %u, "
	      "not DISCONNECTED of %u", w.err ? strerror(w.err) : "no error", w.ev.event, w.ev.id, id);
	oob_get("cm-a-disconnected", 5000);	/* this process alive until the peer has its DISCONNECTED */
	oob_put("cm-done", 1);
}

/*
 * An identifier destroyed in the state "DREQ received": the peer asked for the end (rdma_disconnect), this end saw
 * DISCONNECTED and destroys the identifier without answering (no rdma_disconnect of its own). The kernel's manager
 * sends a DREP at that destroy (cm.c, cm_destroy_id, IB_CM_DREQ_RCVD). This one sends none, and closes the
 * connection's TCP session, which the peer's manager takes as the end at once (conn_session_lost, DREQ sent:
 * DISCONNECTED): the peer's program sees the same, without waiting for its DREQ's deadline (one second). A guard:
 *   cm-destroy-dreq-rcvd  the active side's disconnect ends with DISCONNECTED within 300 ms of its DREQ (measured 0 ms)
 */
static void sc_cm_dreqrcvd_a(void)
{
	int fd = cm_open();
	uint32_t l = cm_create(fd, 1, RCM_PS_TCP, IBV_QPT_RC);
	struct rcm_event_resp ev;

	cm_bind(fd, l, "127.0.0.1", cm_port());
	cm_listen(fd, l, 4);
	oob_put("cm-listening", 1);
	cm_event(fd, RCM_EV_CONNECT_REQUEST, 10000, &ev);
	cm_accept(fd, ev.id, 7, 0x456, 9, 0);
	cm_event(fd, RCM_EV_ESTABLISHED, 10000, &ev);
	cm_event(fd, RCM_EV_DISCONNECTED, 10000, &ev);	/* the peer's DREQ */
	cm_destroy(fd, ev.id);				/* no DREP of the application's */
	oob_get("cm-done", 10000);
	cm_destroy(fd, l);
	rdmany_ucma_close(fd);
}

static void sc_cm_dreqrcvd_b(void)
{
	int fd = cm_open();
	uint32_t id = cm_destroy_connect(fd);
	struct rcm_event_resp ev;
	uint64_t t0, dt;

	t0 = now_ms();
	cm_disconnect(fd, id);	/* the DREQ */
	cm_event(fd, RCM_EV_DISCONNECTED, 5000, &ev);
	dt = now_ms() - t0;
	fprintf(stderr, "  [port %d] DISCONNECTED %llu ms after the DREQ\n", g_port, (unsigned long long)dt);
	CHECK(dt < 300, "DISCONNECTED came %llu ms after the DREQ: the peer's destroy did not end the connection (its "
	      "DREQ deadline is %d ms)", (unsigned long long)dt, 1000);
	oob_put("cm-done", 1);
	cm_destroy(fd, id);
	rdmany_ucma_close(fd);
}
