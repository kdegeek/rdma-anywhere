// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * policy.c - the provider's policy when the engine says that a queue pair failed for its peer's sake (its peer
 * never came, or a send toward a peer that closed in order: rdmany_qp_failed_hook; provider.c, rdmany_qp_failed),
 * checked without a device.
 *
 * The glue (provider.c) is compiled into this program whole, and linked with this system's side of its seam and
 * the engine as the provider is. In a child process per case, RDMANY_ON_LINK_LOSS is set (or not), the glue's own
 * configuration runs (route_config, once, as the first context of a process runs it), and the engine's hook, as
 * that configuration left it, is called as the engine calls it. Under the default (the setting unset, "abort", or a
 * value that is neither) the child must end by the system's stop, rdmany_sys_stop_process, after the policy's three
 * lines on its standard error: on Linux abort() (provider_linux.c), so SIGABRT; on macOS
 * _exit(RDMANY_EXIT_LINK_LOST) (provider_macos.c; the status is rdmany_sys.h's). Under "error" the hook must
 * return, and nothing be said. The children are made unable to dump core (the stop is abort() on Linux).
 *
 * Nothing is opened: no device, no module, no frame.
 *
 * Build: on Linux rdma-core/linux/build-provider.sh makes it, statically, as it makes rdmany_devtest: the program `policy`;
 *        on macOS rdma-core/macos/check-macos.sh (step 15), with the Darwin seam, the engine and the library's own
 *        objects, as the library is made of them.
 * Run:   ./policy        exit 0 when every check passes
 */
#include "../../../rdmany/verbs/provider.c"

#include <signal.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/resource.h>
#include <sys/wait.h>

static int g_checks, g_failed;

#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_failed++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, \
	__LINE__, #cond); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

struct outcome {
	int status;
	char err[4096];		/* the child's standard error */
};

/*
 * One case: in a child, RDMANY_ON_LINK_LOSS = setting (NULL: unset), the glue's configuration, then the engine's
 * hook with these words. 2 when the configuration did not set the hook to the glue's policy. The child's standard
 * error and status are returned in *o.
 */
static void run_case(const char *setting, uint32_t qpn, uint32_t peer, unsigned int waited_ms, const char *why,
		     struct outcome *o)
{
	int fd[2];
	size_t at = 0;
	ssize_t got;
	pid_t pid;

	memset(o, 0, sizeof(*o));
	if (pipe(fd)) {
		perror("policy: pipe");
		exit(2);
	}
	pid = fork();
	if (pid < 0) {
		perror("policy: fork");
		exit(2);
	}
	if (pid == 0) {
		struct rlimit none = { 0, 0 };

		setrlimit(RLIMIT_CORE, &none);
#ifdef __linux__
		prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
#endif
		dup2(fd[1], 2);
		close(fd[0]);
		close(fd[1]);
		if (setting)
			setenv("RDMANY_ON_LINK_LOSS", setting, 1);
		else
			unsetenv("RDMANY_ON_LINK_LOSS");
		pthread_once(&g_once, route_config);
		if (rdmany_qp_failed_hook != rdmany_qp_failed || rdmany_link_lost_hook != rdmany_link_lost)
			_exit(2);
		rdmany_qp_failed_hook(qpn, peer, waited_ms, why);
		_exit(0);
	}
	close(fd[1]);
	while (at + 1 < sizeof(o->err) && (got = read(fd[0], o->err + at, sizeof(o->err) - 1 - at)) > 0)
		at += (size_t)got;
	close(fd[0]);
	if (waitpid(pid, &o->status, 0) != pid) {
		perror("policy: waitpid");
		exit(2);
	}
}

/* The system's stop, as its seam's rdmany_sys_stop_process ends a process. */
#ifdef __APPLE__
#define STOP_NAME "_exit(RDMANY_EXIT_LINK_LOST)"
#else
#define STOP_NAME "abort()"
#endif

static int stopped(const struct outcome *o)
{
#ifdef __APPLE__
	return WIFEXITED(o->status) && WEXITSTATUS(o->status) == RDMANY_EXIT_LINK_LOST;
#else
	return WIFSIGNALED(o->status) && WTERMSIG(o->status) == SIGABRT;
#endif
}

static int returned(const struct outcome *o)
{
	return WIFEXITED(o->status) && WEXITSTATUS(o->status) == 0;
}

static const char *const g_stop_lines =
	"rdmany: the queue pair has failed and its requests with it, so the process stops here "
	"(RDMANY_ON_LINK_LOSS=abort, the default).\n"
	"rdmany: with RDMANY_ON_LINK_LOSS=error the queue pair goes to the error state, its requests complete with "
	"errors, and the process goes on.\n";

/* Under a setting that stops: the system's stop, and the three lines with that first line. */
static void expect_stop(const char *setting, uint32_t qpn, uint32_t peer, unsigned int waited_ms, const char *why,
			const char *first)
{
	struct outcome o;
	char want[1024];

	run_case(setting, qpn, peer, waited_ms, why, &o);
	snprintf(want, sizeof(want), "%s%s", first, g_stop_lines);
	CHECK(stopped(&o), "RDMANY_ON_LINK_LOSS=%s: the process was not stopped by " STOP_NAME " (status 0x%x): %s",
	      setting ? setting : "(unset)", o.status, o.err);
	CHECK(strstr(o.err, want) != NULL, "RDMANY_ON_LINK_LOSS=%s: the message is not the policy's; it reads:\n%s",
	      setting ? setting : "(unset)", o.err);
}

int main(void)
{
	static const char never_line[] =
		"rdmany: queue pair 17, toward queue pair 4242: nothing was heard from its peer in 400 ms.\n";
	struct outcome o;

	/* a peer that never came, as the engine says it (verbs_front.c, peer_never_came) */
	expect_stop(NULL, 17, 4242, 400, "nothing was heard from its peer", never_line);
	expect_stop("abort", 17, 4242, 400, "nothing was heard from its peer", never_line);
	expect_stop("bogus", 17, 4242, 400, "nothing was heard from its peer", never_line);
	run_case("bogus", 17, 4242, 400, "nothing was heard from its peer", &o);
	CHECK(strstr(o.err, "rdmany: RDMANY_ON_LINK_LOSS=bogus is neither 'abort' nor 'error': 'abort' is used\n") != NULL,
	      "a setting that is neither is not said: %s", o.err);
	run_case("error", 17, 4242, 400, "nothing was heard from its peer", &o);
	CHECK(returned(&o), "RDMANY_ON_LINK_LOSS=error: the hook did not return (status 0x%x): %s", o.status, o.err);
	CHECK(o.err[0] == '\0', "RDMANY_ON_LINK_LOSS=error: something was said: %s", o.err);
	/* a send toward a peer that closed in order, as the engine says it (verbs_front.c, peer_left_send): no wait, so no
	 * " in ... ms" */
	expect_stop(NULL, 18, 7, 0, "its peer closed in order (its queue pair destroyed, or its process ended) before it "
		    "took a send of this queue pair", "rdmany: queue pair 18, toward queue pair 7: its peer closed in "
		    "order (its queue pair destroyed, or its process ended) before it took a send of this queue pair.\n");
	run_case("error", 18, 7, 0, "its peer closed in order (its queue pair destroyed, or its process ended) before it "
		 "took a send of this queue pair", &o);
	CHECK(returned(&o) && o.err[0] == '\0', "RDMANY_ON_LINK_LOSS=error, a send toward a peer that left: status 0x%x: %s",
	      o.status, o.err);
	/* receives still waited on when the quiet rule's bound ran out, as the engine says it (verbs_front.c, quiet_within): the
	 * wait they were given */
	expect_stop(NULL, 19, 8, 412, "its peer closed in order (its queue pair destroyed, or its process ended) and its "
		    "receives, still waited on, got nothing", "rdmany: queue pair 19, toward queue pair 8: its peer closed "
		    "in order (its queue pair destroyed, or its process ended) and its receives, still waited on, got nothing "
		    "in 412 ms.\n");
	run_case("error", 19, 8, 412, "its peer closed in order (its queue pair destroyed, or its process ended) and its "
		 "receives, still waited on, got nothing", &o);
	CHECK(returned(&o) && o.err[0] == '\0', "RDMANY_ON_LINK_LOSS=error, receives waited on past the bound: status 0x%x: %s",
	      o.status, o.err);
	printf("policy: %d checks, %d failed\n", g_checks, g_failed);
	return g_failed != 0;
}
