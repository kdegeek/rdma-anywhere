// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * uc_probe.c - what a device with unreliable connected queue pairs does, asked through rdmany/ucdev.h: the device
 * list, and between two devices of one host joined by a cable (a loop), the questions the frame link tblink_uc.c
 * rests on. One process holds both ends, so no address has to travel.
 *
 *   uc_probe list
 *   uc_probe -a <device> -b <device> [-n iterations] [-s bytes] [-w window] <test>...
 *
 * Tests (each makes its own queue pairs and destroys them):
 *   pp       a ping-pong of -s bytes, one message each way per iteration: the time one way
 *   frames   pp at 8, 64, 512, 4096 bytes, receives posted as one whole frame (4096 bytes): what the link does
 *   short    a message shorter than the one frame posted for it: is it taken, with what length
 *   wait     a send with no receive posted: does it wait, and arrive once the receive is posted
 *   wait2    six sends back to back toward two posted receives: which arrive, and what later receives get
 *   batch    six receives and six sends handed over in one call each: the completions as they come
 *   postcost what posting a receive costs, one a call and sixteen a call
 *   sendcost units of eight 4 KiB frames sent by eight calls, then by one call of eight requests: the time in the
 *            calls a frame and the time to the last frame's arrival a unit
 *   held     whether the device holds a sender back when its receiver takes nothing, in each direction, with
 *            either end given its peer first
 *   held2    the same for a pair made at once after another lived and was closed on the same devices
 *   anysrc   whether a queue pair takes a message from a queue pair it is not connected to
 *   owngid   whether the address given for a peer matters on a cable with two ends (each end given its own)
 *   under    a message of one frame into a receive of two: the error the device gives (it ends the queue pair)
 *   bw       a stream of one-frame messages, -w outstanding: bytes a second (the link's pattern)
 *   big      one message of -s bytes into a receive of -s bytes, -n times: bytes a second (the device's own best)
 *   qps      queue pairs made on device a until one is refused: their count and numbers
 *   regs     regions registered on device a until one is refused (16 KiB each): their count
 *
 * Built against the header of the verbs library that serves the device (ucdev_verbs.c): on macOS
 *   cc -O2 -Iinclude bench/uc_probe.c src/ucdev_verbs.c -o uc_probe
 */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "rdmany/ucdev.h"

#define PAGE    16384u

static const struct ucdev_ops *ops = &ucdev_verbs;
static const char *g_a, *g_b;
static uint64_t g_n = 20000;
static uint32_t g_size = 8, g_window = 64;

static uint64_t now_ns(void)
{
	struct timespec ts;

#ifdef __APPLE__
	/* macOS's CLOCK_MONOTONIC steps by a microsecond */
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#endif
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void *pages(size_t len)
{
	void *p = NULL;

	len = (len + PAGE - 1) & ~(size_t)(PAGE - 1);
	if (posix_memalign(&p, PAGE, len))
		return NULL;
	memset(p, 0, len);
	return p;
}

struct end {
	struct ucdev *d;
	struct ucqp *q;
	struct ucdev_addr addr;
	uint8_t *tx, *rx;               /* registered areas */
	size_t len;
	uint32_t txkey, rxkey;
	void *txmr, *rxmr;
};

static void end_close(struct end *e)
{
	if (e->q)
		ops->qp_destroy(e->q);
	if (e->txmr)
		ops->dereg(e->d, e->txmr);
	if (e->rxmr)
		ops->dereg(e->d, e->rxmr);
	if (e->d)
		ops->close(e->d);
	free(e->tx);
	free(e->rx);
	memset(e, 0, sizeof(*e));
}

static int end_open(struct end *e, const char *name, size_t area, uint32_t depth)
{
	int rc;

	memset(e, 0, sizeof(*e));
	e->len = (area + PAGE - 1) & ~(size_t)(PAGE - 1);
	if ((rc = ops->open(name, &e->d))) {
		fprintf(stderr, "open %s: %s\n", name, strerror(-rc));
		return rc;
	}
	e->tx = pages(e->len);
	e->rx = pages(e->len);
	if (!e->tx || !e->rx)
		return -ENOMEM;
	if ((rc = ops->reg(e->d, e->tx, e->len, &e->txkey, &e->txmr)) || (rc = ops->reg(e->d, e->rx, e->len, &e->rxkey, &e->rxmr))) {
		fprintf(stderr, "register %zu bytes on %s: %s\n", e->len, name, strerror(-rc));
		return rc;
	}
	if ((rc = ops->qp_create(e->d, depth, depth, &e->q, &e->addr))) {
		fprintf(stderr, "queue pair on %s: %s\n", name, strerror(-rc));
		return rc;
	}
	return 0;
}

static unsigned g_connect_failures;

/* Both ends opened and connected to each other. A connect made within milliseconds of the destruction of the queue
 * pairs before it on the same rings fails now and then on Apple's device (seen with EFAULT, with a refusal after
 * 25 ms): each failure is said, both ends are closed, and after a wait that grows the pair is made again. */
static uint32_t g_pre;          /* receives each end posts before it is given its peer */
static int g_bfirst;            /* the end b is given its peer first */

static int pair_open(struct end *a, struct end *b, size_t area, uint32_t depth)
{
	int rc = 0;

	for (int try = 0; try < 6; try++) {
		if (try)
			usleep(100000u * (unsigned)try);
		if ((rc = end_open(a, g_a, area, depth)) || (rc = end_open(b, g_b, area, depth))) {
			end_close(a);
			end_close(b);
			return rc;
		}
		/* each end posts its first receives before it is given its peer (g_pre of them), as the link does; then
		 * the two connects, a first unless g_bfirst */
		for (uint32_t i = 0; i < g_pre && !rc; i++) {
			rc = ops->post_recv(a->q, i, a->rx + (size_t)i * UCDEV_FRAME, UCDEV_FRAME, a->rxkey);
			if (!rc)
				rc = ops->post_recv(b->q, i, b->rx + (size_t)i * UCDEV_FRAME, UCDEV_FRAME, b->rxkey);
		}
		if (rc)
			fprintf(stderr, "a receive posted before the connect was refused: %s\n", strerror(-rc));
		else if (g_bfirst ? !(rc = ops->qp_connect(b->q, &a->addr)) && !(rc = ops->qp_connect(a->q, &b->addr)) :
				    !(rc = ops->qp_connect(a->q, &b->addr)) && !(rc = ops->qp_connect(b->q, &a->addr)))
			return 0;
		g_connect_failures++;
		fprintf(stderr, "connect: %s (queue pairs 0x%x on %s and 0x%x on %s; addresses offered: %u and %u; try %d)\n", strerror(-rc), a->addr.qpn, g_a,
			b->addr.qpn, g_b, a->addr.ngid, b->addr.ngid, try + 1);
		end_close(a);
		end_close(b);
	}
	return rc;
}

/* Poll one end until a completion of the wanted kind comes, or ns nanoseconds passed (0: one look). 1: *wc holds
 * it; 0: none; negative: an error, said. Completions of the other kind met on the way are counted in *other. */
static int wait_one(struct end *e, int recv, uint64_t ns, struct ucdev_wc *wc, unsigned *other)
{
	uint64_t t0 = ns ? now_ns() : 0;

	for (;;) {
		int n = ops->poll(e->q, wc, 1);

		if (n < 0) {
			fprintf(stderr, "poll: %s\n", strerror(-n));
			return n;
		}
		if (n == 1) {
			if (wc->status) {
				fprintf(stderr, "completion with status %d (%s, id %" PRIu64 ")\n", wc->status, wc->recv ? "receive" : "send or failed", wc->id);
				return -EIO;
			}
			if (wc->recv == recv)
				return 1;
			if (other)
				(*other)++;
			continue;
		}
		if (!ns || now_ns() - t0 > ns)
			return 0;
	}
}

/* One message of len bytes from x to y, the receive posted as rlen bytes; returns the nanoseconds from the post of
 * the send to the receive's completion seen, or 0 on failure. */
static uint64_t one_way(struct end *x, struct end *y, uint32_t len, uint32_t rlen, uint32_t *got)
{
	struct ucdev_wc wc;
	uint64_t t0;
	int rc;

	if ((rc = ops->post_recv(y->q, 1, y->rx, rlen, y->rxkey))) {
		fprintf(stderr, "post_recv: %s\n", strerror(-rc));
		return 0;
	}
	t0 = now_ns();
	if ((rc = ops->post_send(x->q, 2, x->tx, len, x->txkey))) {
		fprintf(stderr, "post_send: %s\n", strerror(-rc));
		return 0;
	}
	if (wait_one(y, 1, 2000000000ull, &wc, NULL) != 1) {
		fprintf(stderr, "no receive completion within 2 s (%u bytes into %u)\n", len, rlen);
		return 0;
	}
	t0 = now_ns() - t0;
	if (got)
		*got = wc.len;
	if (wait_one(x, 0, 2000000000ull, &wc, NULL) != 1) {
		fprintf(stderr, "no send completion within 2 s\n");
		return 0;
	}
	return t0 ? t0 : 1;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return x < y ? -1 : x > y;
}

static int pp_run(uint32_t len, uint32_t rlen, uint64_t n)
{
	struct end a, b;
	uint64_t *t = calloc(n, sizeof(*t)), sum = 0;
	size_t area = rlen > len ? rlen : len;
	int rc = pair_open(&a, &b, area, 16);

	if (!t)
		rc = -ENOMEM;
	for (uint64_t i = 0; !rc && i < n; i++) {
		uint32_t got = 0;
		uint64_t d1, d2;

		a.tx[0] = (uint8_t)i;
		if (!(d1 = one_way(&a, &b, len, rlen, &got)) || got != len || b.rx[0] != (uint8_t)i) {
			fprintf(stderr, "iteration %" PRIu64 ": a to b failed (got %u of %u bytes)\n", i, got, len);
			rc = -EIO;
			break;
		}
		b.tx[0] = (uint8_t)~i;
		if (!(d2 = one_way(&b, &a, len, rlen, &got)) || got != len || a.rx[0] != (uint8_t)~i) {
			fprintf(stderr, "iteration %" PRIu64 ": b to a failed (got %u of %u bytes)\n", i, got, len);
			rc = -EIO;
			break;
		}
		t[i] = (d1 + d2) / 2;
		sum += t[i];
	}
	if (!rc) {
		qsort(t, n, sizeof(*t), cmp_u64);
		printf("pp %7u B into %7u posted: one way median %.2f us, mean %.2f, p10 %.2f, p99 %.2f, min %.2f (%" PRIu64 " iterations, one thread holds both ends)\n",
		       len, rlen, t[n / 2] / 1e3, sum / (double)n / 1e3, t[n / 10] / 1e3, t[n * 99 / 100] / 1e3, t[0] / 1e3, n);
	}
	free(t);
	end_close(&a);
	end_close(&b);
	return rc;
}

static int t_short(void)
{
	static const uint32_t lens[] = { 1, 8, 100, 2048, 4095, 4096 };
	struct end a, b;
	int rc = pair_open(&a, &b, UCDEV_FRAME, 16), bad = 0;

	for (size_t i = 0; !rc && i < sizeof(lens) / sizeof(lens[0]); i++) {
		uint32_t got = 0;

		memset(a.tx, 0xA0 + (int)i, lens[i]);
		memset(b.rx, 0, UCDEV_FRAME);
		if (!one_way(&a, &b, lens[i], UCDEV_FRAME, &got)) {
			printf("short: %u B into one posted frame of 4096: FAILED\n", lens[i]);
			bad = 1;
			break;
		}
		printf("short: %u B into one posted frame of 4096: taken, length reported %u, first byte %s, byte after %s\n", lens[i], got,
		       b.rx[0] == 0xA0 + i ? "right" : "WRONG", lens[i] < UCDEV_FRAME ? (b.rx[lens[i]] == 0 ? "untouched" : "CHANGED") : "-");
		if (got != lens[i])
			bad = 1;
	}
	end_close(&a);
	end_close(&b);
	return rc ? rc : bad ? -EIO : 0;
}

static int t_wait(void)
{
	struct end a, b;
	struct ucdev_wc wc;
	int rc = pair_open(&a, &b, UCDEV_FRAME, 16), r;
	uint64_t t0;

	if (rc)
		goto out;
	a.tx[0] = 0x5A;
	if ((rc = ops->post_send(a.q, 7, a.tx, 64, a.txkey))) {
		printf("wait: post_send with no receive posted: refused (%s)\n", strerror(-rc));
		goto out;
	}
	t0 = now_ns();
	r = wait_one(&a, 0, 300000000ull, &wc, NULL);
	printf("wait: a send of 64 B with no receive posted at the peer: its completion %s within 300 ms\n",
	       r == 1 ? "CAME" : r == 0 ? "did not come" : "failed");
	if (r < 0) {
		rc = r;
		goto out;
	}
	r = wait_one(&b, 1, 0, &wc, NULL);
	printf("wait: the peer, before it posts: %s\n", r == 0 ? "nothing" : r == 1 ? "A RECEIVE COMPLETION" : "an error");
	if ((rc = ops->post_recv(b.q, 8, b.rx, UCDEV_FRAME, b.rxkey))) {
		printf("wait: post_recv: %s\n", strerror(-rc));
		goto out;
	}
	t0 = now_ns();
	r = wait_one(&b, 1, 1000000000ull, &wc, NULL);
	if (r == 1)
		printf("wait: the receive posted %s later: the message arrived %.1f us after the post, %u B, first byte %s: the send %s\n",
		       "300 ms", (now_ns() - t0) / 1e3, wc.len, b.rx[0] == 0x5A ? "right" : "WRONG", "WAITED (flow control in the device)");
	else
		printf("wait: the receive posted 300 ms later: nothing arrived within 1 s: the message was %s\n", r == 0 ? "DROPPED" : "lost with an error");
	if (r == 1) {
		r = wait_one(&a, 0, 1000000000ull, &wc, NULL);
		printf("wait: the send's completion after the receive was posted: %s\n", r == 1 ? "came" : "DID NOT COME");
	}
	/* a second message with the receive posted first, to show the pair still works */
	if (one_way(&a, &b, 64, UCDEV_FRAME, NULL))
		printf("wait: a further message with its receive posted first: taken (the queue pair still works)\n");
	else
		printf("wait: a further message: FAILED\n");
out:
	end_close(&a);
	end_close(&b);
	return rc;
}

/* A send toward a queue pair that never had a receive posted, then receives posted one at a time: when does the
 * message arrive, and what does a later message find. */
static int t_wait3(void)
{
	struct end a, b;
	struct ucdev_wc wc;
	int rc = pair_open(&a, &b, 8 * UCDEV_FRAME, 16), n;
	uint64_t t0;

	if (rc)
		goto out;
	a.tx[0] = 'M';
	if ((rc = ops->post_send(a.q, 1, a.tx, 64, a.txkey)))
		goto out;
	for (t0 = now_ns(), n = 0; now_ns() - t0 < 300000000ull;)
		if (ops->poll(a.q, &wc, 1) == 1)
			n++;
	printf("wait3: one send (M) toward a queue pair that never had a receive: %d completion(s) at the sender in 300 ms\n", n);
	for (int i = 0; i < 3; i++) {
		if ((rc = ops->post_recv(b.q, 100 + i, b.rx + i * UCDEV_FRAME, UCDEV_FRAME, b.rxkey)))
			goto out;
		for (t0 = now_ns(), n = 0; now_ns() - t0 < 400000000ull && !n;)
			if (ops->poll(b.q, &wc, 1) == 1) {
				printf("wait3: after receive %d was posted: a completion, status %d, id %" PRIu64 ", %u B, first byte '%c', %.1f ms after the post\n", i + 1, wc.status,
				       wc.id, wc.len, b.rx[(wc.id - 100) * UCDEV_FRAME], (now_ns() - t0) / 1e6);
				n++;
			}
		if (!n)
			printf("wait3: after receive %d was posted: nothing in 400 ms\n", i + 1);
		if (i == 1) {
			a.tx[UCDEV_FRAME] = 'N';
			if ((rc = ops->post_send(a.q, 2, a.tx + UCDEV_FRAME, 64, a.txkey)))
				goto out;
			for (t0 = now_ns(), n = 0; now_ns() - t0 < 400000000ull && !n;)
				if (ops->poll(b.q, &wc, 1) == 1) {
					printf("wait3: after a second send (N): a completion, status %d, id %" PRIu64 ", %u B, first byte '%c'\n", wc.status, wc.id, wc.len,
					       b.rx[(wc.id - 100) * UCDEV_FRAME]);
					n++;
				}
			if (!n)
				printf("wait3: after a second send (N): nothing in 400 ms\n");
		}
	}
out:
	end_close(&a);
	end_close(&b);
	return rc;
}

/* More sends than the peer has receives posted, back to back: which arrive, which complete, and what the receives
 * posted afterwards get. */
static int t_wait2(void)
{
	struct end a, b;
	struct ucdev_wc wc;
	int rc = pair_open(&a, &b, 32 * UCDEV_FRAME, 64), sent_done = 0, got = 0, r;
	char seen[64] = "";
	uint64_t t0;

	if (rc)
		goto out;
	for (int i = 0; i < 2; i++)
		if ((rc = ops->post_recv(b.q, 100 + i, b.rx + i * UCDEV_FRAME, UCDEV_FRAME, b.rxkey)))
			goto out;
	for (int i = 0; i < 6; i++) {
		a.tx[i * UCDEV_FRAME] = (uint8_t)('A' + i);
		if ((rc = ops->post_send(a.q, i, a.tx + i * UCDEV_FRAME, 64, a.txkey))) {
			printf("wait2: send %d refused: %s\n", i, strerror(-rc));
			goto out;
		}
	}
	for (t0 = now_ns(); now_ns() - t0 < 300000000ull;) {
		if ((r = ops->poll(a.q, &wc, 1)) == 1) {
			if (wc.status)
				printf("wait2: a completion at the sender with status %d (id %" PRIu64 ")\n", wc.status, wc.id);
			else
				sent_done++;
		}
		if ((r = ops->poll(b.q, &wc, 1)) == 1) {
			if (wc.status) {
				printf("wait2: a completion at the receiver with status %d\n", wc.status);
			} else {
				size_t k = strlen(seen);

				seen[k] = (char)b.rx[(wc.id - 100) * UCDEV_FRAME];
				seen[k + 1] = 0;
				got++;
			}
		}
	}
	printf("wait2: 6 sends of 64 B back to back toward a peer with 2 receives posted: %d sends completed, %d messages arrived (%s) within 300 ms\n", sent_done, got,
	       seen);
	for (int i = 2; i < 6; i++)
		if ((rc = ops->post_recv(b.q, 100 + i, b.rx + i * UCDEV_FRAME, UCDEV_FRAME, b.rxkey)))
			goto out;
	seen[0] = 0;
	got = 0;
	for (t0 = now_ns(); now_ns() - t0 < 500000000ull;) {
		if (ops->poll(a.q, &wc, 1) == 1 && !wc.status)
			sent_done++;
		if (ops->poll(b.q, &wc, 1) == 1 && !wc.status) {
			size_t k = strlen(seen);

			seen[k] = (char)b.rx[(wc.id - 100) * UCDEV_FRAME];
			seen[k + 1] = 0;
			got++;
		}
	}
	printf("wait2: 4 more receives posted 300 ms later: %d more messages arrived (%s) within 500 ms; sends completed in all: %d of 6\n", got, seen, sent_done);
	a.tx[0] = 'Z';
	if ((rc = ops->post_send(a.q, 9, a.tx, 64, a.txkey)))
		goto out;
	seen[0] = 0;
	for (t0 = now_ns(); now_ns() - t0 < 300000000ull;)
		if (ops->poll(b.q, &wc, 1) == 1 && !wc.status) {
			seen[0] = (char)b.rx[(wc.id - 100) * UCDEV_FRAME];
			seen[1] = 0;
			break;
		}
	printf("wait2: one more send (Z) with no receive left: %s%s\n", seen[0] ? "arrived as " : "did not arrive (as it must)", seen);
out:
	end_close(&a);
	end_close(&b);
	return rc;
}

/* Several requests handed over in one call: receives then sends, each alone and together, the completions as they
 * come. */
static int t_batch(void)
{
	static const char *const names[] = { "receives in one call, sends one by one", "receives one by one, sends in one call", "both in one call" };
	int rc = 0;

	if (!ops->post_sendv || !ops->post_recvv) {
		printf("batch: this device takes one request a call\n");
		return 0;
	}
	for (int mode = 0; mode < 3 && !rc; mode++) {
		struct end a, b;
		struct ucdev_wc wc;
		void *va[8];
		uint64_t t0;
		int nr = 0, ns = 0;

		if ((rc = pair_open(&a, &b, 16 * UCDEV_FRAME, 64)))
			break;
		printf("batch: %s:", names[mode]);
		for (int i = 0; i < 6; i++) {
			va[i] = b.rx + i * UCDEV_FRAME;
			a.tx[i * UCDEV_FRAME] = (uint8_t)('a' + i);
		}
		if (mode == 0 || mode == 2)
			rc = ops->post_recvv(b.q, 100, va, 6, b.rxkey);
		else
			for (int i = 0; i < 6 && !rc; i++)
				rc = ops->post_recv(b.q, 100 + i, va[i], UCDEV_FRAME, b.rxkey);
		if (rc) {
			printf(" posting the receives: %s\n", strerror(-rc));
			end_close(&a);
			end_close(&b);
			break;
		}
		if (mode == 1 || mode == 2)
			rc = ops->post_sendv(a.q, 0, a.tx, 6, 100, a.txkey);
		else
			for (int i = 0; i < 6 && !rc; i++)
				rc = ops->post_send(a.q, i, a.tx + i * UCDEV_FRAME, i == 5 ? 100 : UCDEV_FRAME, a.txkey);
		if (rc) {
			printf(" posting the sends: %s\n", strerror(-rc));
			end_close(&a);
			end_close(&b);
			break;
		}
		for (t0 = now_ns(); now_ns() - t0 < 300000000ull && (nr < 6 || ns < 6);) {
			if (ops->poll(b.q, &wc, 1) == 1) {
				printf(" r[id %" PRIu64 " st %d len %u '%c']", wc.id, wc.status, wc.len, wc.id >= 100 && wc.id < 106 ? b.rx[(wc.id - 100) * UCDEV_FRAME] : '?');
				nr++;
			}
			if (ops->poll(a.q, &wc, 1) == 1) {
				printf(" s[id %" PRIu64 " st %d]", wc.id, wc.status);
				ns++;
			}
		}
		printf(" : %d receives, %d sends completed\n", nr, ns);
		end_close(&a);
		end_close(&b);
	}
	return rc;
}

/* What it costs to post receives: one by one, and sixteen in one call (nothing is sent). */
static int t_postcost(void)
{
	for (int mode = 0; mode < 2; mode++) {
		struct end a, b;
		void *va[UCDEV_BATCH];
		uint64_t t0, t1;
		int rc = pair_open(&a, &b, 512 * UCDEV_FRAME, 600), n = 0;

		if (rc)
			return rc;
		t0 = now_ns();
		if (!mode) {
			for (; n < 512 && !rc; n++)
				rc = ops->post_recv(b.q, (uint64_t)n, b.rx + (size_t)n * UCDEV_FRAME, UCDEV_FRAME, b.rxkey);
		} else if (ops->post_recvv) {
			for (; n < 512 && !rc; n += 16) {
				for (int i = 0; i < 16; i++)
					va[i] = b.rx + (size_t)(n + i) * UCDEV_FRAME;
				rc = ops->post_recvv(b.q, (uint64_t)n, va, 16, b.rxkey);
			}
		}
		t1 = now_ns();
		if (rc)
			printf("postcost: a post was refused after %d: %s\n", n, strerror(-rc));
		else if (n)
			printf("postcost: %d receives posted %s: %.0f ns each\n", n, mode ? "sixteen a call" : "one a call", (double)(t1 - t0) / n);
		end_close(&a);
		end_close(&b);
	}
	return 0;
}

static int g_whole_set;
static int whole_mark(uint64_t *t)
{
	if (g_whole_set)
		return 1;
	*t = now_ns();
	g_whole_set = 1;
	return 0;
}
static void whole_reset(void)
{
	g_whole_set = 0;
}

/* sendcost: units of eight frames of 4096 bytes, each unit sent by eight calls or by one call of eight requests,
 * toward receives posted before: the time in the send calls a frame, and the time from the first call to the last
 * frame's arrival a unit (one thread holds both ends). */
static int t_sendcost(void)
{
	for (int mode = 0; mode < 2; mode++) {
		struct end a, b;
		struct ucdev_wc wc[16];
		void *va[UCDEV_BATCH];
		uint64_t units = g_n ? g_n : 20000, in_calls = 0, whole = 0, id = 0, rid = 0;
		int rc = pair_open(&a, &b, 16 * UCDEV_FRAME, 64);

		if (rc)
			return rc;
		if (mode && !ops->post_sendv) {
			printf("sendcost: this device takes one request a call\n");
			end_close(&a);
			end_close(&b);
			return 0;
		}
		memset(a.tx, 0x5a, 8 * UCDEV_FRAME);
		for (uint64_t u = 0; u < units && !rc; u++) {
			uint64_t t0, t1, t2 = 0;
			int got = 0, sent = 0;

			for (int i = 0; i < 8; i++)
				va[i] = b.rx + (size_t)i * UCDEV_FRAME;
			if (ops->post_recvv)
				rc = ops->post_recvv(b.q, rid, va, 8, b.rxkey);
			else
				for (int i = 0; i < 8 && !rc; i++)
					rc = ops->post_recv(b.q, rid + (uint64_t)i, va[i], UCDEV_FRAME, b.rxkey);
			rid += 8;
			if (rc)
				break;
			t0 = now_ns();
			if (mode)
				rc = ops->post_sendv(a.q, id, a.tx, 8, UCDEV_FRAME, a.txkey);
			else
				for (int i = 0; i < 8 && !rc; i++)
					rc = ops->post_send(a.q, id + (uint64_t)i, a.tx + (size_t)i * UCDEV_FRAME, UCDEV_FRAME, a.txkey);
			id += 8;
			t1 = now_ns();
			while (!rc && (got < 8 || sent < 8)) {
				int n = ops->poll(b.q, wc, 16);

				if (n < 0)
					rc = n;
				for (int i = 0; i < n; i++)
					if (wc[i].status)
						rc = -EIO;
					else if (wc[i].recv)
						got++;
				if (got == 8)
					(void)whole_mark(&t2);
				n = ops->poll(a.q, wc, 16);
				if (n < 0)
					rc = n;
				for (int i = 0; i < n; i++)
					if (wc[i].status)
						rc = -EIO;
					else if (!wc[i].recv)
						sent++;
				if (now_ns() - t0 > 2000000000ull)
					rc = -ETIMEDOUT;
			}
			if (u >= 200) {         /* the first units warm the path */
				in_calls += t1 - t0;
				whole += t2 - t0;
			}
			whole_reset();
		}
		if (rc)
			printf("sendcost: %s\n", strerror(-rc));
		else if (units > 200)
			printf("sendcost: units of 8 frames of 4096 B, %s: %.0f ns in the send calls a frame; %.2f us from the first call "
			       "to the last frame's arrival a unit (%llu units, one thread holds both ends)\n",
			       mode ? "one call of eight requests" : "eight calls", (double)in_calls / (double)((units - 200) * 8),
			       (double)whole / (double)(units - 200) / 1e3, (unsigned long long)(units - 200));
		end_close(&a);
		end_close(&b);
	}
	return 0;
}

/* held: does the device hold a sender back whichever end was given its peer first? Each end posts 64 receives before
 * its connect (as the link does); then a sends 400 frames of 4096 B to b, which takes none: how many sends complete
 * within half a second, and how many frames b finds when it looks. Then the same from b to a. Run once with a given
 * its peer first and once with b first. A device that holds a sender back completes 64 sends and delivers 64. */
static int t_held(void)
{
	for (int bfirst = 0; bfirst < 2; bfirst++)
		for (int dir = 0; dir < 2; dir++) {
			struct end a, b, *from, *to;
			struct ucdev_wc wc[16];
			unsigned sent = 0, done = 0, got = 0, bad = 0;
			uint64_t until;
			int rc;

			g_pre = 64;
			g_bfirst = bfirst;
			rc = pair_open(&a, &b, 512 * UCDEV_FRAME, 600);
			g_pre = 0;
			g_bfirst = 0;
			if (rc)
				return rc;
			from = dir ? &b : &a;
			to = dir ? &a : &b;
			memset(from->tx, 0x33, UCDEV_FRAME);
			for (; sent < 400 && !rc; sent++)
				rc = ops->post_send(from->q, 1000 + sent, from->tx, UCDEV_FRAME, from->txkey);
			if (rc && rc != -EAGAIN) {
				printf("held: a send was refused: %s\n", strerror(-rc));
				end_close(&a);
				end_close(&b);
				return rc;
			}
			for (until = now_ns() + 500000000ull; now_ns() < until;) {
				int n = ops->poll(from->q, wc, 16);

				for (int i = 0; i < n; i++) {
					done += !wc[i].recv && !wc[i].status;
					bad += wc[i].status != 0;
				}
				if (n < 0)
					break;
			}
			for (until = now_ns() + 200000000ull; now_ns() < until;) {
				int n = ops->poll(to->q, wc, 16);

				for (int i = 0; i < n; i++) {
					got += wc[i].recv && !wc[i].status;
					bad += wc[i].status != 0;
				}
				if (n < 0)
					break;
			}
			printf("held: %s given its peer first; %u frames from %s to %s, which had 64 receives posted and takes none: %u sends "
			       "completed, %u frames arrived, %u failed: %s\n", bfirst ? "b" : "a", sent, dir ? "b" : "a", dir ? "a" : "b", done,
			       got, bad, done == 64 && got == 64 ? "the sender was held back" : done > got ? "NOT held back: frames were dropped" :
			       "neither");
			end_close(&a);
			end_close(&b);
			usleep(300000);
		}
	return 0;
}

/* held2: the same question right after another pair lived on the same devices, as a program that closes a link and
 * opens it again meets it: a pair is opened, carries 300 frames each way, is closed; at once a new pair is made, each
 * end posts 264 receives one by one, waits `ms` milliseconds, and the two are given their peers (b first, then a,
 * `gap` milliseconds apart); then 600 frames from a to b, which takes none. For several values of the two waits. */
static int t_held2(void)
{
	static const unsigned waits[] = { 0, 2, 5, 10, 20, 60 }, gaps[] = { 0, 5 };

	for (unsigned gi = 0; gi < 2; gi++)
		for (unsigned wi = 0; wi < sizeof(waits) / sizeof(waits[0]); wi++) {
			struct end a, b;
			struct ucdev_wc wc[16];
			unsigned sent = 0, done = 0, got = 0, bad = 0, n = 0;
			uint64_t until;
			int rc;

			/* the pair before: used, then closed */
			if ((rc = pair_open(&a, &b, 16 * UCDEV_FRAME, 64)))
				return rc;
			for (int i = 0; i < 300; i++)
				if (!one_way(&a, &b, 64, UCDEV_FRAME, NULL) || !one_way(&b, &a, 64, UCDEV_FRAME, NULL)) {
					printf("held2: the pair before did not carry its frames\n");
					break;
				}
			end_close(&a);
			end_close(&b);
			/* the new pair, at once */
			if ((rc = end_open(&a, g_a, 512 * UCDEV_FRAME, 800)) || (rc = end_open(&b, g_b, 512 * UCDEV_FRAME, 800))) {
				printf("held2: the new pair could not be made: %s\n", strerror(-rc));
				end_close(&a);
				end_close(&b);
				return rc;
			}
			for (uint32_t i = 0; i < 264 && !rc; i++) {
				rc = ops->post_recv(a.q, i, a.rx + (size_t)i * UCDEV_FRAME, UCDEV_FRAME, a.rxkey);
				if (!rc)
					rc = ops->post_recv(b.q, i, b.rx + (size_t)i * UCDEV_FRAME, UCDEV_FRAME, b.rxkey);
			}
			usleep(waits[wi] * 1000u);
			for (n = 0; n < 40 && !rc; n++) {       /* a connect refused just after a close is tried again */
				if (!(rc = ops->qp_connect(b.q, &a.addr)))
					break;
				rc = 0;
				usleep(100000);
			}
			usleep(gaps[gi] * 1000u);
			for (; n < 40 && !rc; n++) {
				if (!(rc = ops->qp_connect(a.q, &b.addr)))
					break;
				rc = 0;
				usleep(100000);
			}
			if (rc || n >= 40) {
				printf("held2: wait %u ms, %u ms between the connects: the new pair could not be connected\n", waits[wi], gaps[gi]);
				end_close(&a);
				end_close(&b);
				continue;
			}
			memset(a.tx, 0x44, UCDEV_FRAME);
			for (; sent < 600 && !rc; sent++)
				rc = ops->post_send(a.q, 2000 + sent, a.tx, UCDEV_FRAME, a.txkey);
			for (until = now_ns() + 300000000ull; now_ns() < until;) {
				int k = ops->poll(a.q, wc, 16);

				for (int i = 0; i < k; i++) {
					done += !wc[i].recv && !wc[i].status;
					bad += wc[i].status != 0;
				}
				if (k < 0)
					break;
			}
			for (until = now_ns() + 200000000ull; now_ns() < until;) {
				int k = ops->poll(b.q, wc, 16);

				for (int i = 0; i < k; i++) {
					got += wc[i].recv && !wc[i].status;
					bad += wc[i].status != 0;
				}
				if (k < 0)
					break;
			}
			printf("held2: a new pair %u ms after its receives were posted, b given its peer first and a %u ms later (%u connect "
			       "tries refused): %u frames from a to b, which had 264 receives and takes none: %u sends completed, %u arrived, "
			       "%u failed: %s\n", waits[wi], gaps[gi], n, sent, done, got, bad,
			       done == 264 && got == 264 ? "held back" : done > got ? "NOT held back: frames were dropped" : "neither");
			end_close(&a);
			end_close(&b);
		}
	return 0;
}

/* Post n receives of one frame on an end. */
static int recvs(struct end *e, uint32_t n)
{
	int rc = 0;

	for (uint32_t i = 0; i < n && !rc; i++)
		rc = ops->post_recv(e->q, 100 + i, e->rx + (size_t)i * UCDEV_FRAME, UCDEV_FRAME, e->rxkey);
	return rc;
}

/* One frame of 64 B from `from` (first byte `mark`); whether its send completes and whether `to` finds it. */
static void try_frame(const char *what, struct end *from, struct end *to, uint8_t mark)
{
	struct ucdev_wc wc;
	int rc, sent, got;

	from->tx[0] = mark;
	if ((rc = ops->post_send(from->q, 7, from->tx, 64, from->txkey))) {
		printf("%s: the send was refused: %s\n", what, strerror(-rc));
		return;
	}
	sent = wait_one(from, 0, 300000000ull, &wc, NULL);
	got = wait_one(to, 1, 300000000ull, &wc, NULL);
	printf("%s: the send %s; at the receiver %s\n", what, sent == 1 ? "completed" : sent == 0 ? "did not complete" : "failed",
	       got == 1 ? (to->rx[0] == mark || memchr(to->rx, mark, 8 * UCDEV_FRAME) ? "THE FRAME ARRIVED" : "a frame arrived, not this one") :
	       got == 0 ? "nothing arrived" : "an error");
}

/* anysrc: does a queue pair take a message from a queue pair it is not connected to? Three queue pairs: a1 and a2 on
 * the first device, b on the second. a1 and b are connected to each other; a2 is connected toward b, which knows
 * nothing of it. A frame from a1 (the control), then one from a2. */
static int t_anysrc(void)
{
	struct end a1, a2, b;
	int rc;

	memset(&a1, 0, sizeof(a1));
	memset(&a2, 0, sizeof(a2));
	memset(&b, 0, sizeof(b));
	if ((rc = end_open(&a1, g_a, 16 * UCDEV_FRAME, 16)) || (rc = end_open(&a2, g_a, 16 * UCDEV_FRAME, 16)) ||
	    (rc = end_open(&b, g_b, 16 * UCDEV_FRAME, 16)))
		goto out;
	if ((rc = recvs(&a1, 8)) || (rc = recvs(&a2, 8)) || (rc = recvs(&b, 8)))
		goto out;
	printf("anysrc: queue pairs 0x%x and 0x%x on %s, 0x%x on %s\n", a1.addr.qpn, a2.addr.qpn, g_a, b.addr.qpn, g_b);
	if ((rc = ops->qp_connect(a1.q, &b.addr)) || (rc = ops->qp_connect(b.q, &a1.addr))) {
		printf("anysrc: the pair a1 and b could not be connected: %s\n", strerror(-rc));
		goto out;
	}
	if ((rc = ops->qp_connect(a2.q, &b.addr))) {
		printf("anysrc: a second queue pair could not be connected toward b: %s\n", strerror(-rc));
		goto out;
	}
	try_frame("anysrc: from a1, the queue pair b is connected to (the control)", &a1, &b, 0x11);
	try_frame("anysrc: from a2, which b is NOT connected to", &a2, &b, 0x22);
	try_frame("anysrc: from b: at a1, its peer (the control)", &b, &a1, 0x33);
	{
		struct ucdev_wc wc;
		int got = wait_one(&a2, 1, 100000000ull, &wc, NULL);

		printf("anysrc: at a2 meanwhile: %s\n", got == 0 ? "nothing" : got == 1 ? "A FRAME" : "an error");
	}
	try_frame("anysrc: from a1 again (does the pair still work)", &a1, &b, 0x44);
out:
	if (rc)
		printf("anysrc: stopped: %s\n", strerror(-rc));
	end_close(&a1);
	end_close(&a2);
	end_close(&b);
	return 0;
}

/* anysrc2: the same question where the device lets one queue pair only point at a number (anysrc was refused "Resource
 * busy" on Apple's device: a second queue pair of a port toward a number that one of its queue pairs already points
 * at). b points at a2; a1 points at b; a2 is given no peer. A frame from a1 to b (b points elsewhere), then one from b
 * (it goes toward a2, which was never given a peer). */
static int t_anysrc2(void)
{
	struct end a1, a2, b;
	int rc;

	memset(&a1, 0, sizeof(a1));
	memset(&a2, 0, sizeof(a2));
	memset(&b, 0, sizeof(b));
	if ((rc = end_open(&a1, g_a, 16 * UCDEV_FRAME, 16)) || (rc = end_open(&a2, g_a, 16 * UCDEV_FRAME, 16)) ||
	    (rc = end_open(&b, g_b, 16 * UCDEV_FRAME, 16)))
		goto out;
	if ((rc = recvs(&a1, 8)) || (rc = recvs(&a2, 8)) || (rc = recvs(&b, 8)))
		goto out;
	printf("anysrc2: queue pairs 0x%x (a1) and 0x%x (a2) on %s, 0x%x (b) on %s\n", a1.addr.qpn, a2.addr.qpn, g_a, b.addr.qpn, g_b);
	rc = ops->qp_connect(b.q, &a2.addr);
	printf("anysrc2: b given a2 for its peer: %s%s\n", rc ? "FAILED: " : "came", rc ? strerror(-rc) : "");
	if (rc)
		goto out;
	rc = ops->qp_connect(a1.q, &b.addr);
	printf("anysrc2: a1 given b for its peer (b points at a2, not at a1): %s%s\n", rc ? "FAILED: " : "came", rc ? strerror(-rc) : "");
	if (rc)
		goto out;
	try_frame("anysrc2: from a1 to b, which points at a2", &a1, &b, 0x11);
	try_frame("anysrc2: from b, toward a2, which was given no peer", &b, &a2, 0x22);
	{
		struct ucdev_wc wc;
		int got = wait_one(&a1, 1, 100000000ull, &wc, NULL);

		printf("anysrc2: at a1 meanwhile: %s", got == 0 ? "nothing\n" : got == 1 ? "A FRAME" : "an error\n");
		if (got == 1)
			printf(", %u B, first byte 0x%02x (b's frame carried 0x22, a1's own 0x11)\n", wc.len, a1.rx[0]);
	}
	rc = ops->qp_connect(a2.q, &b.addr);
	printf("anysrc2: a2 given b for its peer while a1 points at b: %s%s\n", rc ? "refused: " : "came", rc ? strerror(-rc) : "");
	/* a1 goes; then a2, of another ring than b's, is given b: a pair across ring numbers, each pointing at the other */
	end_close(&a1);
	memset(&a1, 0, sizeof(a1));
	usleep(300000);
	rc = ops->qp_connect(a2.q, &b.addr);
	printf("anysrc2: a1 closed; a2 given b for its peer: %s%s\n", rc ? "refused: " : "came", rc ? strerror(-rc) : "");
	if (!rc) {
		try_frame("anysrc2: from a2 to b (each points at the other now, rings of different numbers)", &a2, &b, 0x77);
		try_frame("anysrc2: from b to a2", &b, &a2, 0x66);
	}
	rc = 0;
out:
	if (rc)
		printf("anysrc2: stopped: %s\n", strerror(-rc));
	end_close(&a1);
	end_close(&a2);
	end_close(&b);
	return 0;
}

/* owngid: is the address a queue pair is given for its peer more than a formality on a cable with two ends? a is
 * given b's queue pair number with a's OWN addresses in place of b's (which resolve with no neighbour to find); b
 * is given a likewise. Then a frame each way. And a wrong number with the right address, for contrast. */
static int t_owngid(void)
{
	struct end a, b;
	struct ucdev_addr x;
	int rc;

	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	if ((rc = end_open(&a, g_a, 16 * UCDEV_FRAME, 16)) || (rc = end_open(&b, g_b, 16 * UCDEV_FRAME, 16)))
		goto out;
	if ((rc = recvs(&a, 8)) || (rc = recvs(&b, 8)))
		goto out;
	x = b.addr;
	x.ngid = a.addr.ngid;
	memcpy(x.gid, a.addr.gid, sizeof(x.gid));
	rc = ops->qp_connect(a.q, &x);
	printf("owngid: a (0x%x) given b's number 0x%x with a's own addresses: the connect %s%s\n", a.addr.qpn, b.addr.qpn, rc ? "FAILED: " : "came",
	       rc ? strerror(-rc) : "");
	if (rc)
		goto out;
	x = a.addr;
	x.ngid = b.addr.ngid;
	memcpy(x.gid, b.addr.gid, sizeof(x.gid));
	rc = ops->qp_connect(b.q, &x);
	printf("owngid: b given a's number with b's own addresses: the connect %s%s\n", rc ? "FAILED: " : "came", rc ? strerror(-rc) : "");
	if (rc)
		goto out;
	try_frame("owngid: from a to b", &a, &b, 0x55);
	try_frame("owngid: from b to a", &b, &a, 0x66);
out:
	if (rc)
		printf("owngid: stopped: %s\n", strerror(-rc));
	end_close(&a);
	end_close(&b);
	return 0;
}

static int t_under(void)
{
	struct end a, b;
	struct ucdev_wc wc;
	int rc = pair_open(&a, &b, 2 * UCDEV_FRAME, 16), r;

	if (rc)
		goto out;
	if ((rc = ops->post_recv(b.q, 1, b.rx, 2 * UCDEV_FRAME, b.rxkey)) || (rc = ops->post_send(a.q, 2, a.tx, 64, a.txkey))) {
		printf("under: post: %s\n", strerror(-rc));
		goto out;
	}
	for (uint64_t t0 = now_ns();;) {
		r = ops->poll(b.q, &wc, 1);
		if (r || now_ns() - t0 > 1000000000ull)
			break;
	}
	if (r == 1)
		printf("under: 64 B (one frame) into a receive of two frames: completion status %d, %s, length %u\n", wc.status, wc.recv ? "a receive" : "not marked a receive",
		       wc.len);
	else
		printf("under: 64 B (one frame) into a receive of two frames: %s within 1 s\n", r == 0 ? "no completion" : "poll failed");
out:
	end_close(&a);
	end_close(&b);
	return rc;
}

/* A stream of messages of `len` bytes from a to b, at most `window` outstanding at the receiver, each receive
 * posted as `rlen`; n messages. */
static int stream(uint32_t len, uint32_t rlen, uint32_t window, uint64_t n, const char *what)
{
	struct end a, b;
	struct ucdev_wc wc[16];
	size_t slot = (rlen + PAGE - 1) & ~(size_t)(PAGE - 1);
	uint64_t sent = 0, done = 0, got = 0, posted = 0, bytes = 0, t0;
	int rc;

	if (rlen <= UCDEV_FRAME)
		slot = UCDEV_FRAME;
	rc = pair_open(&a, &b, slot * window, window + 8);
	if (rc)
		goto out;
	for (; posted < window; posted++)
		if ((rc = ops->post_recv(b.q, posted, b.rx + (posted % window) * slot, rlen, b.rxkey))) {
			fprintf(stderr, "%s: post_recv %" PRIu64 ": %s\n", what, posted, strerror(-rc));
			goto out;
		}
	t0 = now_ns();
	while (got < n) {
		int k;

		/* at most `window` sends not yet seen received: the receiver's slots */
		while (sent < n && sent - got < window && sent - done < window) {
			rc = ops->post_send(a.q, sent, a.tx + (sent % window) * slot, len, a.txkey);
			if (rc == -EAGAIN)
				break;
			if (rc) {
				fprintf(stderr, "%s: post_send %" PRIu64 ": %s\n", what, sent, strerror(-rc));
				goto out;
			}
			sent++;
		}
		if ((k = ops->poll(a.q, wc, 16)) < 0) {
			rc = k;
			goto out;
		}
		for (int i = 0; i < k; i++) {
			if (wc[i].status) {
				fprintf(stderr, "%s: a send failed, status %d\n", what, wc[i].status);
				rc = -EIO;
				goto out;
			}
			done++;
		}
		if ((k = ops->poll(b.q, wc, 16)) < 0) {
			rc = k;
			goto out;
		}
		for (int i = 0; i < k; i++) {
			if (wc[i].status || wc[i].len != len) {
				fprintf(stderr, "%s: receive %" PRIu64 ": status %d, %u bytes of %u\n", what, got, wc[i].status, wc[i].len, len);
				rc = -EIO;
				goto out;
			}
			bytes += wc[i].len;
			got++;
			if (posted < n) {
				if ((rc = ops->post_recv(b.q, posted, b.rx + (posted % window) * slot, rlen, b.rxkey))) {
					fprintf(stderr, "%s: post_recv %" PRIu64 ": %s\n", what, posted, strerror(-rc));
					goto out;
				}
				posted++;
			}
		}
		if (now_ns() - t0 > 20000000000ull) {
			fprintf(stderr, "%s: stalled: %" PRIu64 " sent, %" PRIu64 " completed, %" PRIu64 " received of %" PRIu64 "\n", what, sent, done, got, n);
			rc = -ETIMEDOUT;
			goto out;
		}
	}
	t0 = now_ns() - t0;
	printf("%s: %" PRIu64 " messages of %u B (receives of %u, %u outstanding): %.2f GB/s, %.0f messages/s, %.2f us per message (one thread holds both ends)\n", what, n,
	       len, rlen, window, bytes / (t0 / 1e9) / 1e9, n / (t0 / 1e9), t0 / 1e3 / n);
out:
	end_close(&a);
	end_close(&b);
	return rc;
}

static int t_qps(void)
{
	struct ucdev *d;
	struct ucqp *q[64];
	struct ucdev_addr addr;
	int n = 0, rc = ops->open(g_a, &d);

	if (rc)
		return rc;
	printf("qps on %s:", g_a);
	while (n < 64 && !(rc = ops->qp_create(d, 16, 16, &q[n], &addr))) {
		printf(" 0x%x", addr.qpn);
		n++;
	}
	printf("\nqps: %d made; the next was refused with: %s\n", n, n < 64 ? strerror(-rc) : "(not tried)");
	while (n)
		ops->qp_destroy(q[--n]);
	ops->close(d);
	return 0;
}

static int t_regs(void)
{
	struct ucdev *d;
	void *mr[256];
	uint32_t key, first = 0, last = 0;
	uint8_t *mem = pages(256 * PAGE);
	int n = 0, rc = ops->open(g_a, &d);

	if (rc || !mem)
		return rc ? rc : -ENOMEM;
	while (n < 256 && !(rc = ops->reg(d, mem + (size_t)n * PAGE, PAGE, &key, &mr[n]))) {
		if (!n)
			first = key;
		if (n < 4 || (n >= 62 && n < 67) || n >= 98)
			printf("regs: region %d at %p: key 0x%x\n", n, (void *)(mem + (size_t)n * PAGE), key);
		last = key;
		n++;
	}
	printf("regs on %s: %d regions of 16 KiB made (keys 0x%x to 0x%x); the next was refused with: %s\n", g_a, n, first, last, n < 256 ? strerror(-rc) : "(not tried)");
	while (n)
		ops->dereg(d, mr[--n]);
	ops->close(d);
	free(mem);
	return 0;
}

static int t_list(void)
{
	struct ucdev_info info[16];
	int n = ops->list(info, 16);

	printf("verbs library: %s%s%s\n", ucdev_verbs_library() ? ucdev_verbs_library() : "none", *ucdev_verbs_why() ? ": " : "", ucdev_verbs_why());
	for (int i = 0; i < n && i < 16; i++) {
		printf("%-12s %s lid %u gid ", info[i].name, info[i].active ? "ACTIVE" : "down  ", info[i].lid);
		for (int k = 0; k < 16; k += 2)
			printf("%02x%02x%s", info[i].gid[k], info[i].gid[k + 1], k < 14 ? ":" : "");
		printf(" addrs %u caps 0x%x max_qp %u max_mr %u max_mr_size %" PRIu64 " max_wr %u max_rx_frames %u\n", info[i].addrs, info[i].caps, info[i].max_qp,
		       info[i].max_mr, info[i].max_mr_size, info[i].max_wr, info[i].max_rx_frames);
	}
	if (n <= 0)
		printf("no device\n");
	return 0;
}

int main(int argc, char **argv)
{
	int c, rc = 0;

	while ((c = getopt(argc, argv, "a:b:n:s:w:")) != -1) {
		switch (c) {
		case 'a': g_a = optarg; break;
		case 'b': g_b = optarg; break;
		case 'n': g_n = strtoull(optarg, NULL, 0); break;
		case 's': g_size = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'w': g_window = (uint32_t)strtoul(optarg, NULL, 0); break;
		default: return 2;
		}
	}
	if (optind >= argc) {
		fprintf(stderr, "usage: uc_probe list | uc_probe -a <device> -b <device> [-n iterations] [-s bytes] [-w window] pp|frames|short|wait|wait2|wait3|batch|postcost|under|bw|big|qps|regs ...\n");
		return 2;
	}
	for (; optind < argc && !rc; optind++) {
		const char *t = argv[optind];

		if (!strcmp(t, "list")) {
			rc = t_list();
			continue;
		}
		if (!g_a || (!g_b && strcmp(t, "qps") && strcmp(t, "regs"))) {
			fprintf(stderr, "uc_probe: %s needs -a and -b\n", t);
			return 2;
		}
		if (!strcmp(t, "pp"))
			rc = pp_run(g_size, g_size, g_n);
		else if (!strcmp(t, "frames")) {
			static const uint32_t lens[] = { 8, 64, 512, 4096 };

			for (size_t i = 0; !rc && i < 4; i++)
				rc = pp_run(lens[i], UCDEV_FRAME, g_n);
		} else if (!strcmp(t, "short"))
			rc = t_short();
		else if (!strcmp(t, "wait"))
			rc = t_wait();
		else if (!strcmp(t, "wait2"))
			rc = t_wait2();
		else if (!strcmp(t, "wait3"))
			rc = t_wait3();
		else if (!strcmp(t, "batch"))
			rc = t_batch();
		else if (!strcmp(t, "postcost"))
			rc = t_postcost();
		else if (!strcmp(t, "sendcost"))
			rc = t_sendcost();
		else if (!strcmp(t, "held"))
			rc = t_held();
		else if (!strcmp(t, "held2"))
			rc = t_held2();
		else if (!strcmp(t, "anysrc"))
			rc = t_anysrc();
		else if (!strcmp(t, "anysrc2"))
			rc = t_anysrc2();
		else if (!strcmp(t, "owngid"))
			rc = t_owngid();
		else if (!strcmp(t, "under"))
			rc = t_under();
		else if (!strcmp(t, "bw"))
			rc = stream(UCDEV_FRAME, UCDEV_FRAME, g_window, g_n, "bw");
		else if (!strcmp(t, "big"))
			rc = stream(g_size, g_size, g_window > 2 ? 2 : g_window, g_n, "big");
		else if (!strcmp(t, "qps"))
			rc = t_qps();
		else if (!strcmp(t, "regs"))
			rc = t_regs();
		else {
			fprintf(stderr, "uc_probe: no test named %s\n", t);
			return 2;
		}
		fflush(stdout);
	}
	return rc ? 1 : 0;
}
