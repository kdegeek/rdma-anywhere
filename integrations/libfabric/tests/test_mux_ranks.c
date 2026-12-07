// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * test_mux_ranks.c - multi-rank libfabric test harness for rdmany-ofi-mux.
 *
 * Modes:
 *   alltoall   N ranks exchange tagged, untagged, cq_data, inject, delivery/match
 *              complete, self-send, and large (up to 1 MiB) messages all-to-all,
 *              verified byte-for-byte.
 *   sigstop    Rank 1 pauses at a marker file for SIGSTOP while Rank 5 floods
 *              4 MiB to Rank 1 (> 2 MiB SHM ring -> exercises daemon overflow
 *              FIFO) and all other ranks complete 200+ tagged/untagged messages
 *              without stalling; after SIGCONT, Rank 1 drains & verifies every
 *              byte losslessly.
 *   sigkill    Rank 1 pauses at a marker file for SIGKILL mid-run; all other
 *              ranks continue exchanging traffic cleanly and exit 0.
 *   muxkill    Rank 0 waits for rdmany-muxd to be SIGKILLed while holding a
 *              posted receive and attempting a send; verifies clean FI_EIO
 *              error without hanging.
 *   crossos    Inserts peer's FI_SOCKADDR_IN in foreign OS byte layout
 *              (Darwin sin_len=16,sin_family=2 on Linux; Linux sin_family=2,0
 *              on Darwin) and verifies full exchange under FI_RDMANY_MUX=on.
 *   ping       Simple 2-rank ping-pong (used for bypass & post-kill recovery).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <rdma/fabric.h>
#include <rdma/fi_cm.h>
#include <rdma/fi_domain.h>
#include <rdma/fi_endpoint.h>
#include <rdma/fi_errno.h>
#include <rdma/fi_tagged.h>

#define MAX_RANKS	16
#define LARGE_SIZE	(1u << 20)	/* 1 MiB */

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed)
{
	uint32_t x = seed * 2654435761u + 1u;

	for (size_t i = 0; i < len; i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		buf[i] = (uint8_t)(x & 0xffu);
	}
}

static bool check_pattern(const uint8_t *buf, size_t len, uint32_t seed, size_t *bad_off)
{
	uint32_t x = seed * 2654435761u + 1u;

	for (size_t i = 0; i < len; i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		if (buf[i] != (uint8_t)(x & 0xffu)) {
			if (bad_off)
				*bad_off = i;
			return false;
		}
	}
	return true;
}

static void write_marker(const char *dir, const char *name, const void *data, size_t len)
{
	char tmp[512], dst[512];
	int fd;

	snprintf(tmp, sizeof(tmp), "%s/.%s.tmp.%d", dir, name, (int)getpid());
	snprintf(dst, sizeof(dst), "%s/%s", dir, name);
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		perror("open marker");
		exit(2);
	}
	if (len > 0 && write(fd, data, len) != (ssize_t)len) {
		perror("write marker");
		exit(2);
	}
	close(fd);
	if (rename(tmp, dst) != 0) {
		perror("rename marker");
		exit(2);
	}
}

static int read_marker_wait(const char *dir, const char *name, void *buf, size_t len,
			    uint64_t timeout_ms)
{
	char path[512];
	uint64_t end = now_ms() + timeout_ms;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	while (now_ms() < end) {
		int fd = open(path, O_RDONLY);

		if (fd >= 0) {
			ssize_t n = len ? read(fd, buf, len) : 0;

			close(fd);
			if (n == (ssize_t)len)
				return 0;
		}
		usleep(5000);
	}
	return -ETIMEDOUT;
}

static void file_barrier(const char *dir, const char *phase, int rank, int nranks, int skip_rank)
{
	char name[128];
	uint8_t one = 1;

	snprintf(name, sizeof(name), "bar-%s-r%d", phase, rank);
	write_marker(dir, name, &one, 1);
	for (int r = 0; r < nranks; r++) {
		if (r == skip_rank)
			continue;
		snprintf(name, sizeof(name), "bar-%s-r%d", phase, r);
		if (read_marker_wait(dir, name, &one, 1, 30000) != 0) {
			fprintf(stderr, "rank %d: barrier %s timed out waiting for rank %d\n",
				rank, phase, r);
			exit(3);
		}
	}
}

struct rank_ctx {
	int			rank;
	int			nranks;
	const char		*dir;
	struct fi_info		*info;
	struct fid_fabric	*fabric;
	struct fid_domain	*domain;
	struct fid_av		*av;
	struct fid_cq		*tx_cq;
	struct fid_cq		*rx_cq;
	struct fid_ep		*ep;
	struct sockaddr_in	my_addr;
	struct sockaddr_in	peer_raw[MAX_RANKS];
	fi_addr_t		peers[MAX_RANKS];
};

static void die_fi(int rank, const char *what, int rc)
{
	fprintf(stderr, "rank %d: %s failed: %d (%s)\n", rank, what, rc, fi_strerror(-rc));
	exit(1);
}

static void rank_init(struct rank_ctx *ctx, int rank, int nranks, const char *dir, bool cross_os)
{
	struct fi_info *hints = fi_allocinfo();
	struct fi_av_attr av_attr;
	struct fi_cq_attr cq_attr;
	size_t addrlen = sizeof(ctx->my_addr);
	int rc;

	memset(ctx, 0, sizeof(*ctx));
	ctx->rank = rank;
	ctx->nranks = nranks;
	ctx->dir = dir;

	hints->caps = FI_MSG | FI_TAGGED | FI_DIRECTED_RECV | FI_SOURCE;
	hints->addr_format = FI_SOCKADDR_IN;
	hints->ep_attr->type = FI_EP_RDM;
	hints->fabric_attr->prov_name = strdup("rdmany");

	rc = fi_getinfo(FI_VERSION(1, 20), NULL, NULL, 0, hints, &ctx->info);
	fi_freeinfo(hints);
	if (rc)
		die_fi(rank, "fi_getinfo", rc);

	rc = fi_fabric(ctx->info->fabric_attr, &ctx->fabric, NULL);
	if (rc)
		die_fi(rank, "fi_fabric", rc);
	rc = fi_domain(ctx->fabric, ctx->info, &ctx->domain, NULL);
	if (rc)
		die_fi(rank, "fi_domain", rc);

	memset(&av_attr, 0, sizeof(av_attr));
	av_attr.type = FI_AV_TABLE;
	av_attr.count = MAX_RANKS;
	rc = fi_av_open(ctx->domain, &av_attr, &ctx->av, NULL);
	if (rc)
		die_fi(rank, "fi_av_open", rc);

	memset(&cq_attr, 0, sizeof(cq_attr));
	cq_attr.size = 4096;
	cq_attr.format = FI_CQ_FORMAT_TAGGED;
	rc = fi_cq_open(ctx->domain, &cq_attr, &ctx->tx_cq, NULL);
	if (rc)
		die_fi(rank, "fi_cq_open(tx)", rc);
	rc = fi_cq_open(ctx->domain, &cq_attr, &ctx->rx_cq, NULL);
	if (rc)
		die_fi(rank, "fi_cq_open(rx)", rc);

	rc = fi_endpoint(ctx->domain, ctx->info, &ctx->ep, NULL);
	if (rc)
		die_fi(rank, "fi_endpoint", rc);
	rc = fi_ep_bind(ctx->ep, &ctx->av->fid, 0);
	if (rc)
		die_fi(rank, "fi_ep_bind(av)", rc);
	rc = fi_ep_bind(ctx->ep, &ctx->tx_cq->fid, FI_TRANSMIT);
	if (rc)
		die_fi(rank, "fi_ep_bind(tx_cq)", rc);
	rc = fi_ep_bind(ctx->ep, &ctx->rx_cq->fid, FI_RECV);
	if (rc)
		die_fi(rank, "fi_ep_bind(rx_cq)", rc);
	rc = fi_enable(ctx->ep);
	if (rc)
		die_fi(rank, "fi_enable", rc);

	rc = fi_getname(&ctx->ep->fid, &ctx->my_addr, &addrlen);
	if (rc)
		die_fi(rank, "fi_getname", rc);

	char name[64];

	snprintf(name, sizeof(name), "addr-r%d", rank);
	write_marker(dir, name, &ctx->my_addr, sizeof(ctx->my_addr));

	for (int r = 0; r < nranks; r++) {
		struct sockaddr_in sa;

		snprintf(name, sizeof(name), "addr-r%d", r);
		if (read_marker_wait(dir, name, &sa, sizeof(sa), 30000) != 0) {
			fprintf(stderr, "rank %d: timed out reading addr of rank %d\n", rank, r);
			exit(3);
		}
		ctx->peer_raw[r] = sa;
		if (cross_os && r != rank) {
			/* Flip header bytes to foreign OS layout to exercise rdfi_av_insert normalization. */
			uint8_t *b = (uint8_t *)&sa;
#ifdef __APPLE__
			b[0] = 2;
			b[1] = 0;
#else
			b[0] = (uint8_t)sizeof(sa);
			b[1] = 2;
#endif
		}
		int ins = fi_av_insert(ctx->av, &sa, 1, &ctx->peers[r], 0, NULL);

		if (ins != 1)
			die_fi(rank, "fi_av_insert", ins < 0 ? ins : -FI_EINVAL);
	}
}

static void rank_fini(struct rank_ctx *ctx)
{
	if (ctx->ep)
		fi_close(&ctx->ep->fid);
	if (ctx->rx_cq)
		fi_close(&ctx->rx_cq->fid);
	if (ctx->tx_cq)
		fi_close(&ctx->tx_cq->fid);
	if (ctx->av)
		fi_close(&ctx->av->fid);
	if (ctx->domain)
		fi_close(&ctx->domain->fid);
	if (ctx->fabric)
		fi_close(&ctx->fabric->fid);
	if (ctx->info)
		fi_freeinfo(ctx->info);
}

static int drain_cq_counts(struct rank_ctx *ctx, int *tx_done, int *rx_done,
			   struct fi_cq_tagged_entry *rx_out, int rx_cap, int *rx_stored)
{
	struct fi_cq_tagged_entry e[16];
	ssize_t n;

	n = fi_cq_read(ctx->tx_cq, e, 16);
	if (n == -FI_EAVAIL) {
		struct fi_cq_err_entry err;

		memset(&err, 0, sizeof(err));
		fi_cq_readerr(ctx->tx_cq, &err, 0);
		return -(err.err ? err.err : FI_EIO);
	}
	if (n > 0)
		*tx_done += (int)n;

	n = fi_cq_read(ctx->rx_cq, e, 16);
	if (n == -FI_EAVAIL) {
		struct fi_cq_err_entry err;

		memset(&err, 0, sizeof(err));
		fi_cq_readerr(ctx->rx_cq, &err, 0);
		return -(err.err ? err.err : FI_EIO);
	}
	if (n > 0) {
		for (ssize_t i = 0; i < n; i++) {
			if (rx_out && rx_stored && *rx_stored < rx_cap)
				rx_out[(*rx_stored)++] = e[i];
		}
		*rx_done += (int)n;
	}
	return 0;
}

static void wait_all(struct rank_ctx *ctx, int want_tx, int want_rx,
		     struct fi_cq_tagged_entry *rx_out, int rx_cap, uint64_t timeout_ms)
{
	int tx = 0, rx = 0, stored = 0;
	uint64_t end = now_ms() + timeout_ms;

	while (tx < want_tx || rx < want_rx) {
		int rc = drain_cq_counts(ctx, &tx, &rx, rx_out, rx_cap, &stored);

		if (rc < 0)
			die_fi(ctx->rank, "CQ error during wait_all", rc);
		if (now_ms() >= end) {
			fprintf(stderr, "rank %d: wait_all timed out (tx %d/%d, rx %d/%d)\n",
				ctx->rank, tx, want_tx, rx, want_rx);
			exit(4);
		}
		sched_yield();
	}
}

/* ---- Mode 1: 2x4 all-to-all (tagged, untagged, cq_data, inject, delivery/match, 1 MiB) ---- */

static int run_alltoall(struct rank_ctx *ctx)
{
	int me = ctx->rank, N = ctx->nranks;
	const size_t sizes[] = { 0, 17, 4096, 65536, 262144, LARGE_SIZE };
	const int nsizes = (int)(sizeof(sizes) / sizeof(sizes[0]));

	/* Phase 1: Tagged all-to-all across all sizes including self & 1 MiB, with cq_data */
	for (int s = 0; s < nsizes; s++) {
		size_t sz = sizes[s];
		uint8_t *tx_bufs[MAX_RANKS];
		uint8_t *rx_bufs[MAX_RANKS];
		struct fi_cq_tagged_entry rx_ev[MAX_RANKS];

		for (int r = 0; r < N; r++) {
			tx_bufs[r] = malloc(sz ? sz : 1);
			rx_bufs[r] = calloc(1, sz ? sz : 1);
			fill_pattern(tx_bufs[r], sz, (uint32_t)(me * 1000 + r * 31 + s + 1));
			uint64_t tag = ((uint64_t)r << 32) | ((uint64_t)me << 16) | (uint64_t)s;

			while (fi_trecv(ctx->ep, rx_bufs[r], sz, NULL, ctx->peers[r],
					tag, 0, (void *)(uintptr_t)(r + 1)) == -FI_EAGAIN)
				sched_yield();
		}
		for (int r = 0; r < N; r++) {
			uint64_t tag = ((uint64_t)me << 32) | ((uint64_t)r << 16) | (uint64_t)s;
			uint64_t cqdata = 0xfeed00000000ULL | ((uint64_t)me << 8) | (uint64_t)r;

			while (fi_tsenddata(ctx->ep, tx_bufs[r], sz, NULL, cqdata,
					    ctx->peers[r], tag, (void *)(uintptr_t)(r + 100)) == -FI_EAGAIN) {
				struct fi_cq_tagged_entry dummy;
				(void)fi_cq_read(ctx->tx_cq, &dummy, 0);
				sched_yield();
			}
		}

		wait_all(ctx, N, N, rx_ev, MAX_RANKS, 30000);

		for (int i = 0; i < N; i++) {
			int src = (int)(uintptr_t)rx_ev[i].op_context - 1;
			uint64_t expect_data = 0xfeed00000000ULL | ((uint64_t)src << 8) | (uint64_t)me;

			if (src < 0 || src >= N) {
				fprintf(stderr, "rank %d: bad rx context %d\n", me, src);
				return 1;
			}
			if (rx_ev[i].len != sz || !(rx_ev[i].flags & FI_REMOTE_CQ_DATA) ||
			    rx_ev[i].data != expect_data) {
				fprintf(stderr, "rank %d: size %zu src %d bad len/cqdata (%zu vs %zu, data 0x%llx vs 0x%llx)\n",
					me, sz, src, rx_ev[i].len, sz,
					(unsigned long long)rx_ev[i].data,
					(unsigned long long)expect_data);
				return 1;
			}
		}
		for (int r = 0; r < N; r++) {
			size_t bad = 0;

			if (!check_pattern(rx_bufs[r], sz, (uint32_t)(r * 1000 + me * 31 + s + 1), &bad)) {
				fprintf(stderr, "rank %d: data mismatch from rank %d at size %zu off %zu\n",
					me, r, sz, bad);
				return 1;
			}
			free(tx_bufs[r]);
			free(rx_bufs[r]);
		}
	}

	/* Phase 2: Untagged fi_send/fi_recv + FI_DELIVERY_COMPLETE + FI_MATCH_COMPLETE + fi_tinject */
	uint8_t *utx[MAX_RANKS], *urx[MAX_RANKS];
	size_t usz = 8192;

	for (int r = 0; r < N; r++) {
		utx[r] = malloc(usz);
		urx[r] = calloc(1, usz);
		fill_pattern(utx[r], usz, (uint32_t)(7000 + me * 100 + r));
		if (fi_recv(ctx->ep, urx[r], usz, NULL, ctx->peers[r], (void *)(uintptr_t)(r + 1)) != 0)
			die_fi(me, "fi_recv", -FI_EIO);
	}
	for (int r = 0; r < N; r++) {
		struct iovec iov = { .iov_base = utx[r], .iov_len = usz };
		struct fi_msg msg = {
			.msg_iov = &iov, .iov_count = 1, .addr = ctx->peers[r],
			.context = (void *)(uintptr_t)(r + 200),
		};
		uint64_t fl = (r & 1) ? (FI_COMPLETION | FI_MATCH_COMPLETE) :
					(FI_COMPLETION | FI_DELIVERY_COMPLETE);

		while (fi_sendmsg(ctx->ep, &msg, fl) == -FI_EAGAIN)
			sched_yield();
	}
	wait_all(ctx, N, N, NULL, 0, 30000);
	for (int r = 0; r < N; r++) {
		size_t bad = 0;

		if (!check_pattern(urx[r], usz, (uint32_t)(7000 + r * 100 + me), &bad)) {
			fprintf(stderr, "rank %d: untagged mismatch from rank %d at off %zu\n", me, r, bad);
			return 1;
		}
		free(utx[r]);
		free(urx[r]);
	}

	/* Phase 3: fi_tinject to all peers */
	uint8_t itx[MAX_RANKS][128], irx[MAX_RANKS][128];

	for (int r = 0; r < N; r++) {
		fill_pattern(itx[r], 128, (uint32_t)(9000 + me * 17 + r));
		memset(irx[r], 0, 128);
		if (fi_trecv(ctx->ep, irx[r], 128, NULL, ctx->peers[r], 0xabc0ULL + (uint64_t)r,
			     0, (void *)(uintptr_t)(r + 1)) != 0)
			die_fi(me, "fi_trecv(inject)", -FI_EIO);
	}
	for (int r = 0; r < N; r++) {
		while (fi_tinject(ctx->ep, itx[r], 128, ctx->peers[r], 0xabc0ULL + (uint64_t)me) == -FI_EAGAIN)
			sched_yield();
	}
	wait_all(ctx, 0, N, NULL, 0, 30000);
	for (int r = 0; r < N; r++) {
		if (!check_pattern(irx[r], 128, (uint32_t)(9000 + r * 17 + me), NULL)) {
			fprintf(stderr, "rank %d: tinject mismatch from rank %d\n", me, r);
			return 1;
		}
	}

	file_barrier(ctx->dir, "alltoall-done", me, N, -1);
	printf("ALLTOALL_OK rank=%d\n", me);
	return 0;
}

/* ---- Mode 2: Row-11 SIGSTOP immunity ------------------------------------ */

static int run_sigstop(struct rank_ctx *ctx)
{
	int me = ctx->rank, N = ctx->nranks;
	const int flood_msgs = 64;
	const size_t flood_sz = 65536;	/* 64 * 64 KiB = 4 MiB > 2 MiB SHM RX ring! */
	const int active_iters = 100;
	const size_t active_sz = 4096;
	uint8_t one = 1;

	/* Signal that all ranks are connected and ready; Rank 1 waits for SIGSTOP+SIGCONT. */
	file_barrier(ctx->dir, "pre-stop", me, N, -1);

	if (me == 1) {
		/* Write marker so harness sends SIGSTOP, then spin waiting for harness's post-stop marker. */
		write_marker(ctx->dir, "r1-ready-for-stop", &one, 1);
		if (read_marker_wait(ctx->dir, "r1-go-drain", &one, 1, 30000) != 0) {
			fprintf(stderr, "rank 1: timed out waiting for r1-go-drain\n");
			return 1;
		}
		/* Now receive & verify all 4 MiB that Rank 5 flooded while we were SIGSTOPped! */
		uint8_t *buf = malloc(flood_sz);

		for (int i = 0; i < flood_msgs; i++) {
			memset(buf, 0, flood_sz);
			if (fi_trecv(ctx->ep, buf, flood_sz, NULL, ctx->peers[5],
				     0x5000ULL + (uint64_t)i, 0, (void *)(uintptr_t)(i + 1)) != 0)
				die_fi(me, "fi_trecv(flood)", -FI_EIO);
			wait_all(ctx, 0, 1, NULL, 0, 20000);
			size_t bad = 0;

			if (!check_pattern(buf, flood_sz, (uint32_t)(55000 + i), &bad)) {
				fprintf(stderr, "rank 1: flood msg %d corrupted at off %zu\n", i, bad);
				free(buf);
				return 1;
			}
		}
		free(buf);
		printf("SIGSTOP_R1_RECOVERED_OK\n");
		return 0;
	}

	/* Other ranks wait until harness confirms Rank 1 is SIGSTOPped. */
	if (read_marker_wait(ctx->dir, "r1-is-stopped", &one, 1, 30000) != 0) {
		fprintf(stderr, "rank %d: timed out waiting for r1-is-stopped\n", me);
		return 1;
	}

	/* Rank 5 floods 4 MiB specifically at the SIGSTOPped Rank 1 to overflow Rank 1's SHM ring! */
	if (me == 5) {
		uint8_t *fbuf = malloc(flood_sz);

		for (int i = 0; i < flood_msgs; i++) {
			fill_pattern(fbuf, flood_sz, (uint32_t)(55000 + i));
			while (fi_tsend(ctx->ep, fbuf, flood_sz, NULL, ctx->peers[1],
					0x5000ULL + (uint64_t)i, (void *)(uintptr_t)(i + 1)) == -FI_EAGAIN)
				sched_yield();
			wait_all(ctx, 1, 0, NULL, 0, 10000);
		}
		free(fbuf);
	}

	/* While Rank 1 is STILL SIGSTOPped and its ring is FULL, active pairs exchange 100 msgs each! */
	/* Active pairs across the shared cable: (0<->4), (2<->6), (3<->7), plus (0<->5) */
	int partner = -1;

	if (me == 0) partner = 4;
	else if (me == 4) partner = 0;
	else if (me == 2) partner = 6;
	else if (me == 6) partner = 2;
	else if (me == 3) partner = 7;
	else if (me == 7) partner = 3;

	if (partner >= 0) {
		uint8_t *tx = malloc(active_sz);
		uint8_t *rx = malloc(active_sz);

		for (int i = 0; i < active_iters; i++) {
			fill_pattern(tx, active_sz, (uint32_t)(me * 10000 + i));
			memset(rx, 0, active_sz);
			if (fi_trecv(ctx->ep, rx, active_sz, NULL, ctx->peers[partner],
				     0x7000ULL + (uint64_t)i, 0, (void *)(uintptr_t)(i + 1)) != 0)
				die_fi(me, "fi_trecv(active)", -FI_EIO);
			while (fi_tsend(ctx->ep, tx, active_sz, NULL, ctx->peers[partner],
					0x7000ULL + (uint64_t)i, (void *)(uintptr_t)(i + 1000)) == -FI_EAGAIN)
				sched_yield();
			wait_all(ctx, 1, 1, NULL, 0, 15000);
			if (!check_pattern(rx, active_sz, (uint32_t)(partner * 10000 + i), NULL)) {
				fprintf(stderr, "rank %d: active mismatch iter %d\n", me, i);
				return 1;
			}
		}
		free(tx);
		free(rx);
	}

	/* All non-stopped ranks finish BEFORE Rank 1 is SIGCONTed! */
	file_barrier(ctx->dir, "others-done-while-r1-stopped", me, N, 1);
	if (me == 0)
		write_marker(ctx->dir, "active-ranks-finished", &one, 1);
	printf("SIGSTOP_ACTIVE_OK rank=%d\n", me);
	return 0;
}

/* ---- Mode 3: SIGKILL of 1 rank mid-run ----------------------------------- */

static int run_sigkill(struct rank_ctx *ctx)
{
	int me = ctx->rank, N = ctx->nranks;
	uint8_t one = 1;

	file_barrier(ctx->dir, "pre-kill", me, N, -1);

	if (me == 1) {
		/* Send one message to Rank 5, then signal harness to SIGKILL us. */
		uint8_t msg[256];

		fill_pattern(msg, sizeof(msg), 12345);
		while (fi_tsend(ctx->ep, msg, sizeof(msg), NULL, ctx->peers[5], 0x9999ULL, (void *)1) == -FI_EAGAIN)
			sched_yield();
		wait_all(ctx, 1, 0, NULL, 0, 10000);
		write_marker(ctx->dir, "r1-ready-for-kill", &one, 1);
		pause();	/* wait to be SIGKILLed */
		return 0;
	}

	if (me == 5) {
		uint8_t msg[256];

		if (fi_trecv(ctx->ep, msg, sizeof(msg), NULL, ctx->peers[1], 0x9999ULL, 0, (void *)1) != 0)
			die_fi(me, "fi_trecv(pre-kill)", -FI_EIO);
		wait_all(ctx, 0, 1, NULL, 0, 10000);
	}

	/* Wait for harness to SIGKILL Rank 1 */
	if (read_marker_wait(ctx->dir, "r1-was-killed", &one, 1, 30000) != 0) {
		fprintf(stderr, "rank %d: timed out waiting for r1-was-killed\n", me);
		return 1;
	}

	/* Remaining 7 ranks do an all-to-all (excluding dead Rank 1) and must succeed cleanly! */
	size_t sz = 16384;
	uint8_t *tx[MAX_RANKS] = { 0 }, *rx[MAX_RANKS] = { 0 };
	int cnt = 0;

	for (int r = 0; r < N; r++) {
		if (r == 1)
			continue;
		tx[r] = malloc(sz);
		rx[r] = calloc(1, sz);
		fill_pattern(tx[r], sz, (uint32_t)(33000 + me * 100 + r));
		if (fi_trecv(ctx->ep, rx[r], sz, NULL, ctx->peers[r], 0x8800ULL + (uint64_t)r,
			     0, (void *)(uintptr_t)(r + 1)) != 0)
			die_fi(me, "fi_trecv(post-kill)", -FI_EIO);
		cnt++;
	}
	for (int r = 0; r < N; r++) {
		if (r == 1)
			continue;
		while (fi_tsend(ctx->ep, tx[r], sz, NULL, ctx->peers[r], 0x8800ULL + (uint64_t)me,
				(void *)(uintptr_t)(r + 100)) == -FI_EAGAIN)
			sched_yield();
	}
	wait_all(ctx, cnt, cnt, NULL, 0, 20000);
	for (int r = 0; r < N; r++) {
		if (r == 1)
			continue;
		if (!check_pattern(rx[r], sz, (uint32_t)(33000 + r * 100 + me), NULL)) {
			fprintf(stderr, "rank %d: post-kill mismatch from rank %d\n", me, r);
			return 1;
		}
		free(tx[r]);
		free(rx[r]);
	}

	file_barrier(ctx->dir, "post-kill-done", me, N, 1);
	printf("SIGKILL_SURVIVOR_OK rank=%d\n", me);
	return 0;
}

/* ---- Mode 4: SIGKILL of rdmany-muxd -------------------------------------- */

static int run_muxkill(struct rank_ctx *ctx)
{
	int me = ctx->rank;
	uint8_t one = 1;
	uint8_t buf[256];

	file_barrier(ctx->dir, "pre-muxkill", me, ctx->nranks, -1);

	if (me == 1) {
		/* Peer rank just waits for Rank 0 to finish reporting mux death. */
		(void)read_marker_wait(ctx->dir, "muxkill-r0-done", &one, 1, 15000);
		return 0;
	}

	/* Rank 0 posts a receive that will never arrive, then signals harness to SIGKILL muxd. */
	if (fi_trecv(ctx->ep, buf, sizeof(buf), NULL, FI_ADDR_UNSPEC, 0xdeadbeefULL, 0, (void *)0x42) != 0)
		die_fi(me, "fi_trecv(muxkill)", -FI_EIO);
	write_marker(ctx->dir, "ready-for-muxkill", &one, 1);

	/* Poll rx_cq until we observe FI_EIO / FI_ENOTCONN error (must NOT hang!). */
	uint64_t end = now_ms() + 10000;
	bool got_err = false;
	int err_code = 0;

	while (now_ms() < end) {
		struct fi_cq_tagged_entry e;
		ssize_t n = fi_cq_read(ctx->rx_cq, &e, 1);

		if (n == -FI_EAVAIL) {
			struct fi_cq_err_entry ce;

			memset(&ce, 0, sizeof(ce));
			if (fi_cq_readerr(ctx->rx_cq, &ce, 0) > 0) {
				err_code = ce.err;
				got_err = (ce.err == FI_EIO || ce.err == FI_ENOTCONN);
				break;
			}
		}
		usleep(2000);
	}

	/* Subsequent send must ALSO fail immediately with -FI_EIO / -FI_ENOTCONN. */
	ssize_t send_rc = fi_tsend(ctx->ep, buf, 64, NULL, ctx->peers[1], 1, (void *)0x99);

	write_marker(ctx->dir, "muxkill-r0-done", &one, 1);
	if (!got_err || (send_rc != -FI_EIO && send_rc != -FI_ENOTCONN)) {
		fprintf(stderr, "rank 0: expected FI_EIO after muxkill (got_err=%d err=%d send_rc=%zd)\n",
			got_err, err_code, send_rc);
		return 1;
	}
	printf("MUXKILL_CLEAN_ERROR_OK err=%d send_rc=%zd\n", err_code, send_rc);
	return 0;
}

/* ---- Mode 4b: B7/B12 regression - directed recv wakes with FI_ECONNRESET on peer SIGKILL ---- */

static int run_deadrecv(struct rank_ctx *ctx)
{
	int me = ctx->rank;
	uint8_t one = 1;
	uint8_t buf[256];

	file_barrier(ctx->dir, "pre-deadrecv", me, 2, -1);

	if (me == 1) {
		/* Exchange one small message so both daemons know each other, then wait for SIGKILL. */
		fill_pattern(buf, 64, 7777);
		while (fi_tsend(ctx->ep, buf, 64, NULL, ctx->peers[0], 0x1111ULL, (void *)1) == -FI_EAGAIN)
			sched_yield();
		wait_all(ctx, 1, 0, NULL, 0, 10000);
		write_marker(ctx->dir, "r1-ready-deadrecv", &one, 1);
		pause();
		return 0;
	}

	/* Rank 0 receives warmup message from Rank 1. */
	if (fi_trecv(ctx->ep, buf, 64, NULL, ctx->peers[1], 0x1111ULL, 0, (void *)1) != 0)
		die_fi(me, "fi_trecv(warmup)", -FI_EIO);
	wait_all(ctx, 0, 1, NULL, 0, 10000);

	/* Post a directed receive from Rank 1 (which will be SIGKILLed without ever sending). */
	if (fi_trecv(ctx->ep, buf, sizeof(buf), NULL, ctx->peers[1], 0x2222ULL, 0, (void *)0x77) != 0)
		die_fi(me, "fi_trecv(directed)", -FI_EIO);
	write_marker(ctx->dir, "r0-directed-posted", &one, 1);

	uint64_t end = now_ms() + 10000;
	bool got_err = false;
	int err_code = 0;

	while (now_ms() < end) {
		struct fi_cq_tagged_entry e;
		ssize_t n = fi_cq_read(ctx->rx_cq, &e, 1);

		if (n == -FI_EAVAIL) {
			struct fi_cq_err_entry ce;

			memset(&ce, 0, sizeof(ce));
			if (fi_cq_readerr(ctx->rx_cq, &ce, 0) > 0) {
				err_code = ce.err;
				got_err = (ce.err == FI_ECONNRESET && ce.op_context == (void *)0x77);
				break;
			}
		}
		usleep(2000);
	}
	if (!got_err) {
		fprintf(stderr, "rank 0: expected FI_ECONNRESET for directed recv (got_err=%d err=%d)\n",
			got_err, err_code);
		return 1;
	}
	printf("DEADRECV_CONNRESET_OK err=%d\n", err_code);
	return 0;
}

/* ---- Mode 5/6: ping & crossos -------------------------------------------- */

static int run_ping(struct rank_ctx *ctx, const char *label)
{
	int me = ctx->rank, peer = 1 - me;
	const size_t sz = 131072;	/* 128 KiB (> 1 chunk) */
	uint8_t *tx = malloc(sz);
	uint8_t *rx = calloc(1, sz);

	fill_pattern(tx, sz, (uint32_t)(42000 + me));
	if (fi_trecv(ctx->ep, rx, sz, NULL, ctx->peers[peer], 0x1234ULL, 0, (void *)1) != 0)
		die_fi(me, "fi_trecv(ping)", -FI_EIO);
	while (fi_tsend(ctx->ep, tx, sz, NULL, ctx->peers[peer], 0x1234ULL, (void *)2) == -FI_EAGAIN)
		sched_yield();
	wait_all(ctx, 1, 1, NULL, 0, 15000);
	if (!check_pattern(rx, sz, (uint32_t)(42000 + peer), NULL)) {
		fprintf(stderr, "rank %d: %s mismatch\n", me, label);
		return 1;
	}
	free(tx);
	free(rx);
	file_barrier(ctx->dir, label, me, 2, -1);
	printf("%s_OK rank=%d\n", label, me);
	return 0;
}

int main(int argc, char **argv)
{
	const char *dir = NULL;
	const char *mode = "ping";
	int rank = -1, nranks = 2;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--dir") && i + 1 < argc)
			dir = argv[++i];
		else if (!strcmp(argv[i], "--mode") && i + 1 < argc)
			mode = argv[++i];
		else if (!strcmp(argv[i], "--rank") && i + 1 < argc)
			rank = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--nranks") && i + 1 < argc)
			nranks = atoi(argv[++i]);
	}
	if (!dir || rank < 0 || nranks < 1 || nranks > MAX_RANKS) {
		fprintf(stderr, "usage: %s --dir <dir> --mode <mode> --rank <r> --nranks <N>\n", argv[0]);
		return 2;
	}

	struct rank_ctx ctx;
	bool cross_os = !strcmp(mode, "crossos");

	rank_init(&ctx, rank, nranks, dir, cross_os);

	int rc = 0;

	if (!strcmp(mode, "alltoall"))
		rc = run_alltoall(&ctx);
	else if (!strcmp(mode, "sigstop"))
		rc = run_sigstop(&ctx);
	else if (!strcmp(mode, "sigkill"))
		rc = run_sigkill(&ctx);
	else if (!strcmp(mode, "muxkill"))
		rc = run_muxkill(&ctx);
	else if (!strcmp(mode, "deadrecv"))
		rc = run_deadrecv(&ctx);
	else if (!strcmp(mode, "crossos"))
		rc = run_ping(&ctx, "CROSSOS");
	else
		rc = run_ping(&ctx, "PING");

	rank_fini(&ctx);
	return rc;
}
