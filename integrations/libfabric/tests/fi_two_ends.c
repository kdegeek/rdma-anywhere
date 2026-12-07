// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * fi_two_ends.c - processes with one or two endpoints of the provider rdmany, for tests/run-ack-rows.sh:
 *
 *   fi_two_ends serve2 <port1> <port2> <quiet ms>
 *       two endpoints, listening on 127.0.0.1:<port1> and :<port2>; progresses both for <quiet ms> with no receive
 *       posted, then posts one receive of 4 KiB on each and prints how each completes ("receive on <port>: ok" or
 *       "... error <text>" or "... nothing within 15 s"). Exit status 0.
 *   fi_two_ends ackpair <port1> <port2>
 *       one endpoint; sends 4 KiB to 127.0.0.1:<port1> with FI_MATCH_COMPLETE (its completion waits for the
 *       receiver's match), then, 0.5 s later, 64 B to 127.0.0.1:<port2>; prints when each completed, in ms from
 *       the first send ("send 1: completed after N ms"). Exit status 0.
 *   fi_two_ends twin <port> <portX> <portA>
 *       two endpoints, X on 127.0.0.1:<portX> and A on :<portA>; each posts a receive, then sends "from X" (or
 *       "from A") to 127.0.0.1:<port>; prints what each endpoint received ("X received: for X") within 15 s.
 *   fi_two_ends dirrecv <port> <peer port>
 *       one endpoint with FI_DIRECTED_RECV on 127.0.0.1:<port>, the peer 127.0.0.1:<peer port> in its address vector;
 *       a receive for that peer alone, then a second one, each waited for up to 20 s ("receive N: ok", "receive N:
 *       error <text> after M ms", "receive N: nothing within 20 s"). Exit status 0.
 *   fi_two_ends tagrecv <port> <peer port>
 *       as dirrecv, with tagged receives of tag 1 (FI_TAGGED, FI_DIRECTED_RECV): messages of another tag do not
 *       match them.
 *   fi_two_ends tagstream <port> <dest port> <ms>
 *       one endpoint on 127.0.0.1:<port> sends one tagged message of tag 1 to 127.0.0.1:<dest port>, then messages
 *       of tag 2 (4 KiB) one after the other for <ms> ms, whatever happens to them ("tagstream: N sent, M failed").
 *   fi_two_ends sendfrom <port> <dest port> [linger ms]
 *       one endpoint on 127.0.0.1:<port> sends 64 B to 127.0.0.1:<dest port>, waits for its completion (15 s),
 *       progresses <linger ms> more (0 by default) and exits ("sendfrom: ok" or "sendfrom: error <text>"), closing
 *       its endpoint.
 *   fi_two_ends echo2 <port> <portX> <portA>
 *       one endpoint on 127.0.0.1:<port>, both peers in its address vector; receives two messages, then sends
 *       "for X" to <portX> and "for A" to <portA> and waits for both completions. Exit status 0.
 */
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <rdma/fabric.h>
#include <rdma/fi_cm.h>
#include <rdma/fi_domain.h>
#include <rdma/fi_endpoint.h>
#include <rdma/fi_errno.h>
#include <rdma/fi_tagged.h>

#define CHECK(call)								\
	do {									\
		int ret_ = (int)(call);						\
		if (ret_) {							\
			fprintf(stderr, "fi_two_ends: %s: %s\n", #call, fi_strerror(-ret_)); \
			exit(1);						\
		}								\
	} while (0)

struct end {
	struct fi_info *info;
	struct fid_ep *ep;
	struct fid_cq *cq;
	struct fid_av *av;
	const char *port;
};

static struct fid_fabric *fabric;
static struct fid_domain *domain;

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static uint64_t extra_caps;

static void open_end(struct end *e, const char *port)
{
	struct fi_info *hints = fi_allocinfo();
	struct fi_cq_attr cq_attr = { .format = FI_CQ_FORMAT_CONTEXT };
	struct fi_av_attr av_attr = { .type = FI_AV_TABLE };

	hints->ep_attr->type = FI_EP_RDM;
	hints->caps = FI_MSG | extra_caps;
	hints->fabric_attr->prov_name = strdup("rdmany");
	e->port = port;
	if (port)
		CHECK(fi_getinfo(FI_VERSION(1, 18), "127.0.0.1", port, FI_SOURCE, hints, &e->info));
	else
		CHECK(fi_getinfo(FI_VERSION(1, 18), NULL, NULL, 0, hints, &e->info));
	if (!fabric) {
		CHECK(fi_fabric(e->info->fabric_attr, &fabric, NULL));
		CHECK(fi_domain(fabric, e->info, &domain, NULL));
	}
	CHECK(fi_endpoint(domain, e->info, &e->ep, NULL));
	CHECK(fi_cq_open(domain, &cq_attr, &e->cq, NULL));
	CHECK(fi_av_open(domain, &av_attr, &e->av, NULL));
	CHECK(fi_ep_bind(e->ep, &e->cq->fid, FI_TRANSMIT | FI_RECV));
	CHECK(fi_ep_bind(e->ep, &e->av->fid, 0));
	CHECK(fi_enable(e->ep));
	fi_freeinfo(hints);
}

static fi_addr_t add_peer(struct end *e, const char *port)
{
	struct sockaddr_in sa = { .sin_family = AF_INET };
	fi_addr_t a;

	inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
	sa.sin_port = htons((uint16_t)atoi(port));
	if (fi_av_insert(e->av, &sa, 1, &a, 0, NULL) != 1) {
		fprintf(stderr, "fi_two_ends: fi_av_insert failed\n");
		exit(1);
	}
	return a;
}

/* one completion of e, if any: 1 ok, -1 an error (its text in err), 0 none; *ctx is its context */
static int poll_end(struct end *e, void **ctx, const char **err)
{
	struct fi_cq_entry c;
	struct fi_cq_err_entry ee = { 0 };
	ssize_t r = fi_cq_read(e->cq, &c, 1);

	if (r == 1) {
		*ctx = c.op_context;
		return 1;
	}
	if (r == -FI_EAVAIL) {
		(void)fi_cq_readerr(e->cq, &ee, 0);
		*ctx = ee.op_context;
		*err = fi_strerror(ee.err);
		return -1;
	}
	return 0;
}

static void post(struct end *e, int send, void *buf, size_t len, fi_addr_t a, void *ctx, uint64_t flags)
{
	double t0 = now_s();
	ssize_t r;

	do {
		if (send) {
			struct iovec iov = { .iov_base = buf, .iov_len = len };
			struct fi_msg m = { .msg_iov = &iov, .iov_count = 1, .addr = a, .context = ctx };

			r = fi_sendmsg(e->ep, &m, flags | FI_COMPLETION);
		} else {
			r = fi_recv(e->ep, buf, len, NULL, flags ? a : FI_ADDR_UNSPEC, ctx);	/* flags: directed */
		}
		if (r == -FI_EAGAIN) {
			void *c;
			const char *er;

			(void)poll_end(e, &c, &er);
		}
	} while (r == -FI_EAGAIN && now_s() - t0 < 15);
	if (r) {
		printf("%s refused: %s\n", send ? "send" : "receive", fi_strerror((int)-r));
		fflush(stdout);
		exit(1);
	}
}

int main(int argc, char **argv)
{
	static char b1[4096], b2[4096], bx[64], ba[64];
	struct fi_context c1, c2, cx, ca;
	struct end e[2];
	void *ctx;
	const char *err;
	double t0;

	if (argc < 4 || (strcmp(argv[1], "serve2") && strcmp(argv[1], "ackpair") && strcmp(argv[1], "twin") &&
			 strcmp(argv[1], "echo2") && strcmp(argv[1], "dirrecv") && strcmp(argv[1], "sendfrom") &&
			 strcmp(argv[1], "tagrecv") && strcmp(argv[1], "tagstream")) ||
	    (strcmp(argv[1], "ackpair") && strcmp(argv[1], "dirrecv") && strcmp(argv[1], "sendfrom") &&
	     strcmp(argv[1], "tagrecv") && argc < 5)) {
		fprintf(stderr, "usage: fi_two_ends serve2 <port1> <port2> <quiet ms> | ackpair <port1> <port2> | "
			"twin <port> <portX> <portA> | echo2 <port> <portX> <portA>\n");
		return 2;
	}
	if (!strcmp(argv[1], "serve2")) {
		int done[2] = { 0, 0 };

		open_end(&e[0], argv[2]);
		open_end(&e[1], argv[3]);
		t0 = now_s();
		while (now_s() - t0 < atol(argv[4]) / 1000.0)
			for (int i = 0; i < 2; i++)
				(void)poll_end(&e[i], &ctx, &err);
		post(&e[0], 0, b1, sizeof(b1), 0, &c1, 0);
		post(&e[1], 0, b2, sizeof(b2), 0, &c2, 0);
		t0 = now_s();
		while ((!done[0] || !done[1]) && now_s() - t0 < 15) {
			for (int i = 0; i < 2; i++) {
				int r = poll_end(&e[i], &ctx, &err);

				if (r && !done[i]) {
					done[i] = 1;
					printf("receive on %s: %s%s\n", e[i].port, r > 0 ? "ok" : "error ", r > 0 ? "" : err);
				}
			}
		}
		for (int i = 0; i < 2; i++)
			if (!done[i])
				printf("receive on %s: nothing within 15 s\n", e[i].port);
		/* the match acknowledgements go out with progress */
		t0 = now_s();
		while (now_s() - t0 < 1)
			for (int i = 0; i < 2; i++)
				(void)poll_end(&e[i], &ctx, &err);
		fflush(stdout);
		return 0;
	}
	if (!strcmp(argv[1], "dirrecv")) {
		fi_addr_t peer;

		extra_caps = FI_DIRECTED_RECV;
		open_end(&e[0], argv[2]);
		peer = add_peer(&e[0], argv[3]);
		for (int k = 1; k <= 2; k++) {
			int r = 0;

			post(&e[0], 0, b1, sizeof(b1), peer, &c1, 1);
			t0 = now_s();
			while (now_s() - t0 < 20 && !(r = poll_end(&e[0], &ctx, &err)))
				;
			if (r > 0)
				printf("receive %d: ok\n", k);
			else if (r < 0)
				printf("receive %d: error %s after %.0f ms\n", k, err, (now_s() - t0) * 1000);
			else
				printf("receive %d: nothing within 20 s\n", k);
			fflush(stdout);
		}
		return 0;
	}
	if (!strcmp(argv[1], "tagrecv") || !strcmp(argv[1], "tagstream")) {
		fi_addr_t peer;

		extra_caps = FI_TAGGED | (strcmp(argv[1], "tagrecv") ? 0 : FI_DIRECTED_RECV);
		open_end(&e[0], argv[2]);
		peer = add_peer(&e[0], argv[3]);
		if (!strcmp(argv[1], "tagrecv")) {
			for (int k = 1; k <= 2; k++) {
				int r = 0;
				ssize_t ret;

				do {
					ret = fi_trecv(e[0].ep, b1, sizeof(b1), NULL, peer, 1, 0, &c1);
					if (ret == -FI_EAGAIN)
						(void)poll_end(&e[0], &ctx, &err);
				} while (ret == -FI_EAGAIN);
				t0 = now_s();
				while (now_s() - t0 < 20 && !(r = poll_end(&e[0], &ctx, &err)))
					;
				if (r > 0)
					printf("receive %d: ok\n", k);
				else if (r < 0)
					printf("receive %d: error %s after %.0f ms\n", k, err, (now_s() - t0) * 1000);
				else
					printf("receive %d: nothing within 20 s\n", k);
				fflush(stdout);
			}
			return 0;
		}
		{
			unsigned long sent = 0, failed = 0;
			ssize_t ret;
			double until = now_s() + atol(argv[4]) / 1000.0;

			do {
				ret = fi_tsend(e[0].ep, b1, 64, NULL, peer, 1, &c1);
				if (ret == -FI_EAGAIN)
					(void)poll_end(&e[0], &ctx, &err);
			} while (ret == -FI_EAGAIN);
			double next = now_s() + 1;

			while (now_s() < until) {
				int r = poll_end(&e[0], &ctx, &err);

				if (now_s() >= next) {
					printf("tagstream: %lu sent, %lu failed so far\n", sent, failed);
					fflush(stdout);
					next += 1;
				}

				if (r < 0)
					failed++;
				ret = fi_tsend(e[0].ep, b2, sizeof(b2), NULL, peer, 2, &c2);
				if (!ret)
					sent++;
				else if (ret != -FI_EAGAIN && ret != -FI_ENOMEM)
					failed++;
			}
			printf("tagstream: %lu sent, %lu failed\n", sent, failed);
			fflush(stdout);
			return 0;
		}
	}
	if (!strcmp(argv[1], "sendfrom")) {
		fi_addr_t dest;
		int r = 0;

		open_end(&e[0], argv[2]);
		dest = add_peer(&e[0], argv[3]);
		post(&e[0], 1, b1, 64, dest, &c1, 0);
		t0 = now_s();
		while (now_s() - t0 < 15 && !(r = poll_end(&e[0], &ctx, &err)))
			;
		printf("sendfrom: %s%s\n", r > 0 ? "ok" : r < 0 ? "error " : "nothing within 15 s", r < 0 ? err : "");
		fflush(stdout);
		t0 = now_s();
		while (argc > 4 && now_s() - t0 < atol(argv[4]) / 1000.0)
			(void)poll_end(&e[0], &ctx, &err);
		fi_close(&e[0].ep->fid);
		return 0;
	}
	if (!strcmp(argv[1], "ackpair")) {
		fi_addr_t d1, d2;
		double t1 = -1, t2 = -1;

		open_end(&e[0], NULL);
		d1 = add_peer(&e[0], argv[2]);
		d2 = add_peer(&e[0], argv[3]);
		t0 = now_s();
		post(&e[0], 1, b1, sizeof(b1), d1, &c1, FI_MATCH_COMPLETE);
		while (now_s() - t0 < 0.5)
			if (poll_end(&e[0], &ctx, &err) && ctx == &c1 && t1 < 0) {
				t1 = now_s() - t0;
				printf("send 1: completed after %.0f ms%s%s\n", t1 * 1000, err ? ", error " : "", err ? err : "");
			}
		post(&e[0], 1, b2, 64, d2, &c2, 0);
		err = NULL;
		while ((t1 < 0 || t2 < 0) && now_s() - t0 < 20) {
			int r = poll_end(&e[0], &ctx, &err);

			if (!r)
				continue;
			if (ctx == &c1 && t1 < 0) {
				t1 = now_s() - t0;
				printf("send 1: %s after %.0f ms%s\n", r > 0 ? "completed" : "failed", t1 * 1000,
				       r > 0 ? "" : err);
			} else if (ctx == &c2 && t2 < 0) {
				t2 = now_s() - t0;
				printf("send 2: %s after %.0f ms\n", r > 0 ? "completed" : "failed", t2 * 1000);
			}
		}
		if (t1 < 0)
			printf("send 1: nothing within 20 s\n");
		if (t2 < 0)
			printf("send 2: nothing within 20 s\n");
		fflush(stdout);
		return 0;
	}
	if (!strcmp(argv[1], "twin")) {
		int gx = 0, ga = 0;
		fi_addr_t dx, da;

		open_end(&e[0], argv[3]);
		open_end(&e[1], argv[4]);
		dx = add_peer(&e[0], argv[2]);
		da = add_peer(&e[1], argv[2]);
		post(&e[0], 0, bx, sizeof(bx), 0, &cx, 0);
		post(&e[1], 0, ba, sizeof(ba), 0, &ca, 0);
		strcpy(b1, "from X");
		strcpy(b2, "from A");
		post(&e[0], 1, b1, 8, dx, &c1, 0);
		post(&e[1], 1, b2, 8, da, &c2, 0);
		t0 = now_s();
		while ((!gx || !ga) && now_s() - t0 < 15) {
			if (poll_end(&e[0], &ctx, &err) > 0 && ctx == &cx) {
				gx = 1;
				printf("X received: %s\n", bx);
			}
			if (poll_end(&e[1], &ctx, &err) > 0 && ctx == &ca) {
				ga = 1;
				printf("A received: %s\n", ba);
			}
		}
		if (!gx)
			printf("X received: nothing within 15 s\n");
		if (!ga)
			printf("A received: nothing within 15 s\n");
		fflush(stdout);
		return 0;
	}
	{
		fi_addr_t dx, da;
		int got = 0, sent = 0;

		open_end(&e[0], argv[2]);
		dx = add_peer(&e[0], argv[3]);
		da = add_peer(&e[0], argv[4]);
		post(&e[0], 0, b1, 64, 0, &c1, 0);
		post(&e[0], 0, b2, 64, 0, &c2, 0);
		t0 = now_s();
		while (got < 2 && now_s() - t0 < 15)
			if (poll_end(&e[0], &ctx, &err) && (ctx == &c1 || ctx == &c2))
				got++;
		printf("echo2: received %d\n", got);
		strcpy(bx, "for X");
		strcpy(ba, "for A");
		post(&e[0], 1, bx, 8, dx, &cx, 0);
		post(&e[0], 1, ba, 8, da, &ca, 0);
		t0 = now_s();
		while (sent < 2 && now_s() - t0 < 15)
			if (poll_end(&e[0], &ctx, &err) && (ctx == &cx || ctx == &ca))
				sent++;
		printf("echo2: sent %d\n", sent);
		/* stays a moment, so that its peers read what it sent before it closes */
		t0 = now_s();
		while (now_s() - t0 < 2)
			(void)poll_end(&e[0], &ctx, &err);
		fflush(stdout);
		return 0;
	}
}
