// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * perf_badclient <port> nsizes|size|depth|random - a client of a rdmany_perf listener on 127.0.0.1 whose parameters are
 * out of range: a count of sizes past the 32 of struct params (nsizes 1000), a size of 4 GiB less one, sends in flight
 * of four billion, or 160 random bytes (the struct's length). The listener must refuse it and close the connection
 * (bench/rdmany_perf.c, params_bad); then it awaits the next client. Exit 0: the connection was closed by the listener
 * within 15 s; 1 otherwise. The struct's layout is rdmany_perf's (all fields 32-bit, in this host's order).
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define MAX_SIZES 32

struct params {
	uint32_t mode;
	uint32_t nsizes;
	uint32_t sizes[MAX_SIZES];
	uint32_t iters, iters_large, warm, depth, verify, reverse;
};

int main(int argc, char **argv)
{
	struct params pr;
	struct sockaddr_in sa;
	struct timeval tv = { 15, 0 };
	const char *kind;
	char c;
	int fd, tries = 0;

	if (argc != 3) {
		fprintf(stderr, "usage: perf_badclient <port> nsizes|size|depth|random\n");
		return 2;
	}
	kind = argv[2];
	memset(&pr, 0, sizeof(pr));
	pr.mode = 1;
	pr.nsizes = 1;
	pr.sizes[0] = 4096;
	pr.iters = 100;
	pr.iters_large = 10;
	pr.warm = 10;
	pr.depth = 16;
	if (!strcmp(kind, "nsizes"))
		pr.nsizes = 1000;
	else if (!strcmp(kind, "size"))
		pr.sizes[0] = 0xffffffffu;
	else if (!strcmp(kind, "depth"))
		pr.depth = 4000000000u;
	else if (!strcmp(kind, "random")) {
		FILE *r = fopen("/dev/urandom", "r");

		if (!r || fread(&pr, sizeof(pr), 1, r) != 1)
			return 2;
		fclose(r);
		pr.nsizes |= 0x10000;   /* (random, and never a count in range) */
	} else {
		fprintf(stderr, "perf_badclient: nsizes, size, depth or random\n");
		return 2;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)atoi(argv[1]));
	inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
	for (;;) {
		fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0)
			return 2;
		if (!connect(fd, (struct sockaddr *)&sa, sizeof(sa)))
			break;
		close(fd);
		if (++tries > 100) {
			fprintf(stderr, "perf_badclient: no listener on port %s\n", argv[1]);
			return 1;
		}
		usleep(100000);
	}
	if (write(fd, &pr, sizeof(pr)) != (ssize_t)sizeof(pr)) {
		fprintf(stderr, "perf_badclient: the parameters could not be sent\n");
		return 1;
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	if (read(fd, &c, 1) != 0) {
		fprintf(stderr, "perf_badclient %s: the listener did not close the connection\n", kind);
		return 1;
	}
	printf("perf_badclient %s: refused, the connection closed by the listener\n", kind);
	close(fd);
	return 0;
}
