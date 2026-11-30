/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * What the Darwin tests share: a check that ends the test with its file and
 * line, "ok" lines, and a bound on every wait (one on the whole test, with
 * alarm(), and one on each completion or descriptor wait), so that a
 * failure ends the test instead of hanging it. Applications' headers only.
 */
#ifndef RDMANY_TESTS_DARWIN_CHECK_H
#define RDMANY_TESTS_DARWIN_CHECK_H

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <infiniband/verbs.h>

/* The whole test, then each single wait. */
#define TEST_TIMEOUT_S 120
#define WAIT_MS 5000

static inline void __attribute__((noreturn))
check_fail(const char *file, int line, const char *what, int err)
{
	fprintf(stderr, "FAIL %s:%d: %s (%d: %s)\n", file, line, what, err,
		strerror(err));
	exit(1);
}

/* cond must hold; errno is printed as a hint. */
#define CHECK(cond)                                                            \
	do {                                                                   \
		if (!(cond))                                                   \
			check_fail(__FILE__, __LINE__, #cond, errno);          \
	} while (0)

/* expr returns 0 or an errno value (most verbs calls). */
#define CHECK_RC(expr)                                                         \
	do {                                                                   \
		int check_rc_ = (expr);                                        \
		if (check_rc_)                                                 \
			check_fail(__FILE__, __LINE__, #expr, check_rc_);      \
	} while (0)

#define OK(...)                                                                \
	do {                                                                   \
		printf("ok ");                                                 \
		printf(__VA_ARGS__);                                           \
		printf("\n");                                                  \
	} while (0)

static inline void test_alarm(int sig)
{
	static const char msg[] = "FAIL: the test did not end in time\n";
	ssize_t ret;

	(void)sig;
	ret = write(STDERR_FILENO, msg, sizeof(msg) - 1);
	(void)ret;
	_exit(1);
}

static inline void test_start(const char *name)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGALRM, test_alarm);
	alarm(TEST_TIMEOUT_S);
	printf("# %s\n", name);
}

static inline int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* One completion from cq: 1, or 0 if none came within WAIT_MS, or < 0. */
static inline int wait_wc(struct ibv_cq *cq, struct ibv_wc *wc)
{
	int64_t end = now_ms() + WAIT_MS;
	int n;

	do {
		n = ibv_poll_cq(cq, 1, wc);
		if (n)
			return n;
	} while (now_ms() < end);
	return 0;
}

/* 1 if fd becomes readable within timeout_ms, 0 if not, -1 on error. */
static inline int fd_readable(int fd, int timeout_ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int n;

	do {
		n = poll(&pfd, 1, timeout_ms);
	} while (n < 0 && errno == EINTR);
	if (n < 0)
		return -1;
	return (n > 0 && (pfd.revents & POLLIN)) ? 1 : 0;
}

/* The device of this name in a list from ibv_get_device_list(), or NULL. */
static inline struct ibv_device *find_device(struct ibv_device **list,
					     const char *name)
{
	int i;

	for (i = 0; list[i]; i++)
		if (!strcmp(ibv_get_device_name(list[i]), name))
			return list[i];
	return NULL;
}

#endif /* RDMANY_TESTS_DARWIN_CHECK_H */
