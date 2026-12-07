// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * fi_setup_peer.c - a small libfabric program for tests/run-setup-rows.sh, over the provider rdmany:
 *
 *   fi_setup_peer open-close
 *       opens a fabric, a domain and an endpoint and closes them without enabling the endpoint (its shared receive
 *       context never bound to a CQ). Prints "open-close: ok".
 *   fi_setup_peer send <IPv4 address> <port> <size> [<size2>]
 *       sends one message of <size> bytes to the endpoint named <address>:<port> (the provider dials it there) and
 *       waits up to 15 s for its completion; with <size2>, then a second one. Exit status 0: completed; 1: completed
 *       with an error, or the send was refused; 2: nothing within 15 s.
 *   fi_setup_peer send-late <IPv4 address> <port> <size> <delay ms>
 *       as send, after <delay ms> with its endpoint open (its device's end up, nothing dialled yet).
 *   fi_setup_peer serve <port> <quiet ms> <receives> <size>
 *       listens on 127.0.0.1:<port>, progresses for <quiet ms> with no receive posted (a message that comes then is
 *       unexpected), then posts <receives> receives of <size> bytes one after the other and prints how each completes
 *       ("receive N: ok <length received>" or "receive N: error <text>"), waiting up to 15 s for each. Exit status 0.
 *   fi_setup_peer stream <IPv4 address> <port> <count>
 *       sends <count> messages one after the other (8 B, 1000 B, 4 KiB, 70,000 B, 200,000 B in turn), each waited for
 *       up to 15 s, whatever happens to them (a refused send is tried again after 10 ms, at most 15 s); prints how
 *       many completed, failed, were refused or had no completion. Exit status 0.
 *   fi_setup_peer sink <port> <seconds>
 *       listens on 127.0.0.1:<port> and receives (1 MiB buffers) until a message that begins with "STOP" comes, then
 *       prints what it received and exits 0; after <seconds> without one, exits 3.
 *
 * Every message sent by send and stream begins with "STOP" when it has room (sink's end mark: run-mutation.sh's good
 * client); stream's messages are sent from a buffer whose "STOP" is overwritten, so that they never end a sink.
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <rdma/fabric.h>
#include <rdma/fi_cm.h>
#include <rdma/fi_domain.h>
#include <rdma/fi_endpoint.h>
#include <rdma/fi_errno.h>

#define CHECK(call)								\
	do {									\
		int ret_ = (int)(call);						\
		if (ret_) {							\
			fprintf(stderr, "fi_setup_peer: %s: %s\n", #call, fi_strerror(-ret_)); \
			exit(1);						\
		}								\
	} while (0)

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	struct fi_info *hints, *info;
	struct fid_fabric *fabric;
	struct fid_domain *domain;
	struct fid_ep *ep;
	struct fid_cq *cq;
	struct fid_av *av;
	struct fi_cq_attr cq_attr = { .format = FI_CQ_FORMAT_CONTEXT };
	struct fi_av_attr av_attr = { .type = FI_AV_TABLE };
	struct sockaddr_in sa = { .sin_family = AF_INET };
	struct fi_context ctx;
	fi_addr_t dest;
	size_t size;
	char *buf;
	double t0;
	ssize_t ret;

	if (argc < 2 || (strcmp(argv[1], "open-close") && (strcmp(argv[1], "send") || argc < 5) &&
			 (strcmp(argv[1], "send-late") || argc < 6) &&
			 (strcmp(argv[1], "serve") || argc < 6) && (strcmp(argv[1], "stream") || argc < 5) &&
			 (strcmp(argv[1], "sink") || argc < 4))) {
		fprintf(stderr, "usage: fi_setup_peer open-close | send <IPv4 address> <port> <size> [<size2>] | "
			"send-late <IPv4 address> <port> <size> <delay ms> | "
			"serve <port> <quiet ms> <receives> <size> | stream <IPv4 address> <port> <count> | "
			"sink <port> <seconds>\n");
		return 2;
	}
	hints = fi_allocinfo();
	hints->ep_attr->type = FI_EP_RDM;
	hints->caps = FI_MSG;
	hints->fabric_attr->prov_name = strdup("rdmany");
	if (!strcmp(argv[1], "serve") || !strcmp(argv[1], "sink"))
		CHECK(fi_getinfo(FI_VERSION(1, 18), "127.0.0.1", argv[2], FI_SOURCE, hints, &info));
	else
		CHECK(fi_getinfo(FI_VERSION(1, 18), NULL, NULL, 0, hints, &info));
	CHECK(fi_fabric(info->fabric_attr, &fabric, NULL));
	CHECK(fi_domain(fabric, info, &domain, NULL));
	CHECK(fi_endpoint(domain, info, &ep, NULL));
	if (!strcmp(argv[1], "open-close")) {
		CHECK(fi_close(&ep->fid));
		CHECK(fi_close(&domain->fid));
		CHECK(fi_close(&fabric->fid));
		fi_freeinfo(info);
		fi_freeinfo(hints);
		printf("open-close: ok\n");
		return 0;
	}
	if (!strcmp(argv[1], "serve"))
		cq_attr.format = FI_CQ_FORMAT_MSG;	/* its receives' lengths */
	CHECK(fi_cq_open(domain, &cq_attr, &cq, NULL));
	CHECK(fi_av_open(domain, &av_attr, &av, NULL));
	CHECK(fi_ep_bind(ep, &cq->fid, FI_TRANSMIT | FI_RECV));
	CHECK(fi_ep_bind(ep, &av->fid, 0));
	CHECK(fi_enable(ep));
	if (!strcmp(argv[1], "serve")) {
		long quiet = atol(argv[3]);
		int n = atoi(argv[4]);

		size = strtoul(argv[5], NULL, 0);
		buf = calloc(1, size);
		t0 = now_s();
		while (now_s() - t0 < quiet / 1000.0)
			(void)fi_cq_read(cq, NULL, 0);
		for (int i = 1; i <= n; i++) {
			do {
				ret = fi_recv(ep, buf, size, NULL, FI_ADDR_UNSPEC, &ctx);
				if (ret == -FI_EAGAIN)
					(void)fi_cq_read(cq, NULL, 0);
			} while (ret == -FI_EAGAIN);
			if (ret) {
				printf("receive %d: refused at once: %s\n", i, fi_strerror((int)-ret));
				continue;
			}
			t0 = now_s();
			for (;;) {
				struct fi_cq_msg_entry e;
				struct fi_cq_err_entry err = { 0 };

				ret = fi_cq_read(cq, &e, 1);
				if (ret == 1) {
					printf("receive %d: ok %zu\n", i, e.len);
					break;
				}
				if (ret == -FI_EAVAIL) {
					(void)fi_cq_readerr(cq, &err, 0);
					printf("receive %d: error %s\n", i, fi_strerror(err.err));
					break;
				}
				if (now_s() - t0 > 15) {
					printf("receive %d: nothing within 15 s\n", i);
					break;
				}
			}
		}
		fflush(stdout);
		return 0;
	}
	if (!strcmp(argv[1], "sink")) {
		double limit = atof(argv[3]);
		unsigned long ok = 0, bad = 0;

		size = 1u << 20;
		buf = calloc(1, size);
		t0 = now_s();
		while (now_s() - t0 < limit) {
			do {
				ret = fi_recv(ep, buf, size, NULL, FI_ADDR_UNSPEC, &ctx);
				if (ret == -FI_EAGAIN)
					(void)fi_cq_read(cq, NULL, 0);
			} while (ret == -FI_EAGAIN && now_s() - t0 < limit);
			if (ret)
				break;
			while (now_s() - t0 < limit) {
				struct fi_cq_entry e;
				struct fi_cq_err_entry err = { 0 };

				ret = fi_cq_read(cq, &e, 1);
				if (ret == 1) {
					ok++;
					if (!memcmp(buf, "STOP", 4)) {
						printf("sink: the end mark after %lu messages and %lu failed receives\n",
						       ok - 1, bad);
						fflush(stdout);
						goto sink_close;
					}
					memset(buf, 0, 4);
					break;
				}
				if (ret == -FI_EAVAIL) {
					(void)fi_cq_readerr(cq, &err, 0);
					bad++;
					break;
				}
			}
		}
		printf("sink: no end mark within %.0f s (%lu messages, %lu failed receives)\n", limit, ok, bad);
		fflush(stdout);
		ret = 3;
		if (0) {
sink_close:
			ret = 0;
		}
		/* the endpoint closed, whatever it holds (a retry under way included) */
		CHECK(fi_close(&ep->fid));
		CHECK(fi_close(&av->fid));
		CHECK(fi_close(&cq->fid));
		CHECK(fi_close(&domain->fid));
		CHECK(fi_close(&fabric->fid));
		printf("sink: closed\n");
		fflush(stdout);
		return (int)ret;
	}
	if (inet_pton(AF_INET, argv[2], &sa.sin_addr) != 1) {
		fprintf(stderr, "fi_setup_peer: %s is not an IPv4 address\n", argv[2]);
		return 2;
	}
	sa.sin_port = htons((uint16_t)atoi(argv[3]));
	if (fi_av_insert(av, &sa, 1, &dest, 0, NULL) != 1) {
		fprintf(stderr, "fi_setup_peer: fi_av_insert failed\n");
		return 2;
	}
	if (!strcmp(argv[1], "stream")) {
		static const size_t sizes[] = { 8, 1000, 4096, 70000, 200000 };
		unsigned long n = strtoul(argv[4], NULL, 0), done = 0, failed = 0, refused = 0, silent = 0;

		buf = calloc(1, 200000);
		for (unsigned long i = 0; i < n; i++) {
			size = sizes[i % 5];
			t0 = now_s();
			do {
				ret = fi_send(ep, buf, size, NULL, dest, &ctx);
				if (ret == -FI_EAGAIN)
					(void)fi_cq_read(cq, NULL, 0);
				else if (ret) {
					struct timespec nap = { 0, 10000000 };

					nanosleep(&nap, NULL);
				}
			} while (ret && now_s() - t0 < 15);
			if (ret) {
				refused++;
				continue;
			}
			for (;;) {
				struct fi_cq_entry e;
				struct fi_cq_err_entry err = { 0 };

				ret = fi_cq_read(cq, &e, 1);
				if (ret == 1) {
					done++;
					break;
				}
				if (ret == -FI_EAVAIL) {
					(void)fi_cq_readerr(cq, &err, 0);
					failed++;
					break;
				}
				if (now_s() - t0 > 15) {
					silent++;
					break;
				}
			}
		}
		printf("stream: %lu sent: %lu completed, %lu failed, %lu refused, %lu without a completion\n", n, done,
		       failed, refused, silent);
		fflush(stdout);
		return 0;
	}
	if (!strcmp(argv[1], "send-late")) {
		t0 = now_s();
		while (now_s() - t0 < atol(argv[5]) / 1000.0)
			(void)fi_cq_read(cq, NULL, 0);
		argc = 5;	/* one message */
	}
	size = strtoul(argv[4], NULL, 0);
	buf = calloc(1, size);
	if (size >= 4)
		memcpy(buf, "STOP", 4);
	t0 = now_s();
	do {
		ret = fi_send(ep, buf, size, NULL, dest, &ctx);
		if (ret == -FI_EAGAIN)
			(void)fi_cq_read(cq, NULL, 0);
	} while (ret == -FI_EAGAIN && now_s() - t0 < 15);
	if (ret) {
		printf("send: refused at once: %s\n", fi_strerror((int)-ret));
		return 1;
	}
	for (int k = 0; k < (argc > 5 ? 2 : 1); k++) {
		if (k) {
			size = strtoul(argv[5], NULL, 0);
			buf = realloc(buf, size ? size : 1);
			t0 = now_s();
			do {
				ret = fi_send(ep, buf, size, NULL, dest, &ctx);
				if (ret == -FI_EAGAIN)
					(void)fi_cq_read(cq, NULL, 0);
			} while (ret == -FI_EAGAIN && now_s() - t0 < 15);
			if (ret) {
				printf("send 2: refused at once: %s\n", fi_strerror((int)-ret));
				return 1;
			}
		}
		for (;;) {
			struct fi_cq_entry e;
			struct fi_cq_err_entry err = { 0 };

			ret = fi_cq_read(cq, &e, 1);
			if (ret == 1) {
				printf("send%s: completed\n", k ? " 2" : "");
				break;
			}
			if (ret == -FI_EAVAIL) {
				(void)fi_cq_readerr(cq, &err, 0);
				printf("send%s: completed with an error: %s\n", k ? " 2" : "", fi_strerror(err.err));
				return 1;
			}
			if (now_s() - t0 > 15) {
				printf("send%s: nothing within 15 s\n", k ? " 2" : "");
				return 2;
			}
		}
	}
	fflush(stdout);
	return 0;
}
