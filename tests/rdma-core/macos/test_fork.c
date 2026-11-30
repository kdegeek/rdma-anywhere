/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * test_fork: what the ported libibverbs answers about fork(), over the loop
 * test provider, the only provider of the test library. When every
 * registered provider says fork() needs no advice with it, upstream's third
 * answer: ibv_is_fork_initialized() says IBV_FORK_UNNEEDED and
 * ibv_fork_init() returns 0. Otherwise the answer of a system that cannot
 * give the advice: IBV_FORK_DISABLED, and ENOSYS from ibv_fork_init().
 *
 * The loop provider says yes unless LOOP_FORK_NEEDED is set and not empty
 * (tests/darwin/loop.c). A program asks once in practice, so each answer is
 * checked in a process of its own. Run as "make check" runs it, with no
 * argument and LOOP_FORK_NEEDED unset, the test checks the yes, then runs
 * itself again (fork(), then execvp() of its own argv[0]) with
 * LOOP_FORK_NEEDED=1, where it checks the no, and requires that run to end
 * with status 0. Run by hand with LOOP_FORK_NEEDED=1, it checks the no only.
 *
 * In each process the answer is checked before any device is listed (a
 * program is told to call ibv_fork_init() first), then with loop0 open and
 * a memory region registered: the same answers, as upstream answers 0 after
 * a registration too when fork support is not needed.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <infiniband/verbs.h>

#include "check.h"

#define LOOP_FORK_ENV "LOOP_FORK_NEEDED"

static const char *status_name(enum ibv_fork_status status)
{
	switch (status) {
	case IBV_FORK_DISABLED:
		return "IBV_FORK_DISABLED";
	case IBV_FORK_ENABLED:
		return "IBV_FORK_ENABLED";
	case IBV_FORK_UNNEEDED:
		return "IBV_FORK_UNNEEDED";
	}
	return "an unknown status";
}

/* Each call twice: ibv_fork_init() must change neither answer. */
static void check_answers(bool needed, const char *when)
{
	enum ibv_fork_status want = needed ? IBV_FORK_DISABLED :
					     IBV_FORK_UNNEEDED;
	int want_rc = needed ? ENOSYS : 0;

	CHECK(ibv_is_fork_initialized() == want);
	CHECK(ibv_fork_init() == want_rc);
	CHECK(ibv_is_fork_initialized() == want);
	CHECK(ibv_fork_init() == want_rc);
	OK("%s: ibv_is_fork_initialized() says %s, ibv_fork_init() "
	   "returns %d", when, status_name(want), want_rc);
}

static void check_with_region(bool needed)
{
	static char buf[4096];
	struct ibv_device **list;
	struct ibv_device *dev;
	struct ibv_context *ctx;
	struct ibv_pd *pd;
	struct ibv_mr *mr;

	list = ibv_get_device_list(NULL);
	CHECK(list);
	dev = find_device(list, "loop0");
	CHECK(dev);
	ctx = ibv_open_device(dev);
	CHECK(ctx);
	pd = ibv_alloc_pd(ctx);
	CHECK(pd);
	mr = ibv_reg_mr(pd, buf, sizeof(buf), IBV_ACCESS_LOCAL_WRITE);
	CHECK(mr);

	check_answers(needed, "loop0 open, a region registered");

	CHECK_RC(ibv_dereg_mr(mr));
	CHECK_RC(ibv_dealloc_pd(pd));
	CHECK_RC(ibv_close_device(ctx));
	ibv_free_device_list(list);
}

/* This program again, with the provider saying no; its status must be 0. */
static void run_again(char **argv)
{
	int status;
	pid_t pid;

	CHECK(setenv(LOOP_FORK_ENV, "1", 1) == 0);
	/* an inherited SIG_IGN would have the child reaped unseen */
	signal(SIGCHLD, SIG_DFL);
	fflush(stdout);
	fflush(stderr);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		execvp(argv[0], argv);
		fprintf(stderr, "FAIL execvp(%s): %s\n", argv[0],
			strerror(errno));
		_exit(127);
	}
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	OK("the run with %s=1 passed", LOOP_FORK_ENV);
}

int main(int argc, char **argv)
{
	const char *v = getenv(LOOP_FORK_ENV);
	bool needed = v && *v;
	const char *name = needed ? "test_fork (" LOOP_FORK_ENV " set)" :
				    "test_fork";

	test_start(name);
	check_answers(needed, "before any device is listed");
	check_with_region(needed);
	if (!needed)
		run_again(argv);
	printf("%s: passed\n", name);
	return 0;
}
