// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * policy.c - the provider's policy when the engine says that a queue pair failed while its link was not lost (its
 * peer never came, a send toward a peer that closed in order, receives waited on past the quiet rule's bound, a
 * reliable message lost beyond its retry count: rdmany_qp_failed_hook; provider.c, rdmany_qp_failed), checked
 * without a device.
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
 * A queue pair whose owner reads its statuses (rdmanydv_qp_reads_status, as librdmacm calls it for every queue pair
 * made through it) is an error under the default, a stop under an explicit "abort", silent under "error"; a lost
 * link stops the process only when it carries a queue pair that is not so marked. A queue pair of another provider
 * is refused. A marked datagram queue pair or loopback one is in neither of its link's counts
 * (link-loss-marked-uncounted).
 *
 * context-end-uncounts: a context that ends with connected queue pairs its application left on a link that another
 * context keeps takes their twins out of the link's count of queue pairs, as their destroys would have
 * (rdmany_ctx_forget_left, from rdmany_free_context): a later loss of that link stops nothing. Its must-fail run is
 * here too, a child with RDMANY_TEST_END_KEEPS_COUNT=1 (this program's copy of the glue is built with
 * RDMANY_TESTING, defined below): the loss must then stop the process, for those queue pairs.
 *
 * pass-close: a thread that holds a context's lock closes a link while that link's helper has an event of the glue's
 * to raise (rdmany_raise_all, in the helper's pass): the pass only tries the context's lock and g_ctx_lock, so the
 * close, which waits for the helper (tb_close), ends; the event stays marked and the next pass takes it. The link is a
 * loop link of the engine inside this process (rdmany_backend_tbloop). Its must-fail child runs with
 * RDMANY_TEST_PASS_WAITS=1 (the pass waits for those locks, as before): the close then waits for ever, and the
 * child's bound ends it with a FAIL line.
 *
 * Nothing of the system is opened: no device, no module, no frame (pass-close's loop link is the engine's, in the
 * process).
 *
 * Build: on Linux rdma-core/linux/build-provider.sh makes it, statically, as it makes rdmany_devtest: the program `policy`;
 *        on macOS rdma-core/macos/check-macos.sh (step 15), with the Darwin seam, the engine and the library's own
 *        objects, as the library is made of them.
 * Run:   ./policy        exit 0 when every check passes
 */
/* the glue's test switches (RDMANY_TEST_END_KEEPS_COUNT, RDMANY_TEST_PASS_WAITS), in this program's own copy of it
 * only */
#define RDMANY_TESTING 1
#include "../../../rdmany/verbs/provider.c"
#include "rdmany/backend.h"	/* rdmany_backend_tbloop: pass-close's link */

#include <signal.h>
#include <stdarg.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/resource.h>
#include <sys/wait.h>

static int g_checks, g_failed;
static int g_mark;		/* the case's queue pair's owner reads its statuses (rdmanydv_qp_reads_status) */
static int g_link_qps = -1;	/* >= 0: the case is a lost link carrying that many queue pairs, */
static int g_link_rs_qps;	/* of which that many are marked so */
static int g_link_uncounted;	/* and that many marked queue pairs the link does not count beside them, datagram ones
				 * (even) and loopback ones (odd) */
static int g_end_case;		/* the case is context-end-uncounts (main) */
static int g_pass_case;		/* the case is pass-close (main) */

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

/* a FAIL line, "FAIL file:line: condition: " and the message, written whole */
static void __attribute__((format(printf, 4, 5))) fline_check(const char *file, int line, const char *cond,
								 const char *fmt, ...)
{
	char b[FLINE_MAX];
	va_list ap;
	size_t n;
	int k = snprintf(b, sizeof(b), "FAIL %s:%d: %s: ", file, line, cond);

	n = k > 0 ? (size_t)k : 0;
	if (n < sizeof(b)) {
		va_start(ap, fmt);
		k = vsnprintf(b + n, sizeof(b) - n, fmt, ap);
		va_end(ap);
		n += k > 0 ? (size_t)k : 0;
	}
	fline_put(fileno(stderr), b, sizeof(b), n);
}

#define PASS_CLOSE_BOUND_MS 3000

static void *pass_close_bound(void *arg)
{
	char b[256];
	int k;

	(void)arg;
	usleep(PASS_CLOSE_BOUND_MS * 1000);
	k = snprintf(b, sizeof(b), "FAIL pass-close: the link's close waited %d ms for its helper, whose pass waits for a "
		     "lock that the closing thread holds", PASS_CLOSE_BOUND_MS);
	fline_put(fileno(stderr), b, sizeof(b), k > 0 ? (size_t)k : 0);
	_exit(7);
}

/*
 * pass-close, in its child. A context of the glue's (one queue pair, its LAST_WQE_REACHED marked: with no shared
 * receive queue, taking the mark says nothing to the system) is on the list the helper's pass walks, and an event is
 * due. This thread holds the context's lock, opens a loop link whose helper runs a pass every millisecond, waits
 * until a pass has come to the glue's locks, and closes the link with the lock still held. Then: the mark must still
 * be there (nothing taken without the context's lock) and still due (g_ev_due), and the next pass, the lock free,
 * takes it. 0, else a line and 2 (the case could not be set up), 7 (the bound: the close waited), 8 or 9.
 */
static void pass_close_child(void)
{
	struct rdmany_context *fc = calloc(1, sizeof(*fc));
	struct rdmany_qp *fq = calloc(1, sizeof(*fq));
	struct ibv_device *dev;
	struct ibv_context *eng;
	unsigned int before;
	pthread_t bound;

	if (!fc || !fq)
		_exit(2);
	pthread_mutex_init(&fc->lock, NULL);
	fq->ev_due = RDMANY_EV_LAST_WQE;
	fc->qps = fq;
	pthread_mutex_lock(&g_ctx_lock);
	fc->all_next = g_contexts;
	g_contexts = fc;
	pthread_mutex_unlock(&g_ctx_lock);
	pthread_mutex_lock(&fc->lock);
	__atomic_add_fetch(&g_ev_due, 1, __ATOMIC_RELEASE);
	before = __atomic_load_n(&g_test_raise_entries, __ATOMIC_RELAXED);
	setenv("RDMANY_TB_HELPER_US", "1000", 1);	/* read at the link's open */
	dev = rdmany_verbs_device_add(&rdmany_backend_tbloop, "loop:24:9", "policy pass-close");
	eng = dev ? eng_ibv_open_device(dev) : NULL;
	if (!eng) {
		fprintf(stderr, "pass-close: the loop link did not open: %s\n", strerror(errno));
		_exit(2);
	}
	for (int i = 0; i < 2000 && __atomic_load_n(&g_test_raise_entries, __ATOMIC_RELAXED) == before; i++)
		usleep(1000);
	if (__atomic_load_n(&g_test_raise_entries, __ATOMIC_RELAXED) == before) {
		fprintf(stderr, "pass-close: no pass of the link's helper came to the glue's events in 2 s\n");
		_exit(2);
	}
	if (pthread_create(&bound, NULL, pass_close_bound, NULL))
		_exit(2);
	eng_ibv_close_device(eng);		/* the link's close waits for its helper to end (tb_close) */
	pthread_mutex_unlock(&fc->lock);
	if (!__atomic_load_n(&fq->ev_due, __ATOMIC_ACQUIRE)) {
		fprintf(stderr, "pass-close: the event was taken while its context's lock was held elsewhere\n");
		_exit(8);
	}
	if (!__atomic_load_n(&g_ev_due, __ATOMIC_ACQUIRE)) {
		fprintf(stderr, "pass-close: the event passed over is no longer due: no later pass would take it\n");
		_exit(8);
	}
	rdmany_raise_all();			/* the next pass, the lock free */
	if (__atomic_load_n(&fq->ev_due, __ATOMIC_ACQUIRE)) {
		fprintf(stderr, "pass-close: a pass with the lock free did not take the event\n");
		_exit(9);
	}
	_exit(0);
}

/* A queue pair of this provider as rdmanydv_qp_reads_status and the link count see one, with no device: a context
 * of this provider (its device's operations are the provider's), the link it lives on, and a twin (or not). */
static struct rdmany_qp *fake_qp(uint32_t qpn, struct rdmany_link *link, int twin, const struct verbs_device_ops *ops)
{
	struct rdmany_context *ctx = calloc(1, sizeof(*ctx));
	struct rdmany_qp *qp = calloc(1, sizeof(*qp));
	struct verbs_device *vd = calloc(1, sizeof(*vd));

	if (!ctx || !qp || !vd)
		_exit(2);
	vd->ops = ops;
	ctx->vctx.context.device = &vd->device;
	ctx->vctx.context.abi_compat = __VERBS_ABI_IS_EXTENDED;
	ctx->link = link;
	qp->ibv_qp.context = &ctx->vctx.context;
	qp->ibv_qp.qp_num = qpn;
	if (twin)
		qp->eng = &qp->ibv_qp;	/* stands for a twin; never used as one */
	return qp;
}

/* a FAIL line written whole (fline_check, above) */
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_failed++; fline_check(__FILE__, __LINE__, #cond, \
	__VA_ARGS__); } } while (0)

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
		if (g_mark && rdmanydv_qp_reads_status(&fake_qp(qpn, NULL, 0, &rdmany_dev_ops)->ibv_qp))
			_exit(3);
		if (g_pass_case)
			pass_close_child();
		if (g_end_case) {
			/* a context on link c9 ends with five queue pairs left: an RC and a UC one with twins (the two the
			 * link counts, as rdmany_twin_qp counted them), a datagram one and a loopback one with twins (never
			 * counted), and one without a twin (never counted); another context keeps the link */
			struct rdmany_link *l = rdmany_links_get(g_links, G_NLINKS, "c9", "rdmany9 (a test)");
			struct rdmany_context *ctx = calloc(1, sizeof(*ctx));

			if (!l || !ctx)
				_exit(2);
			ctx->link = l;
			for (int k = 0; k < 5; k++) {
				struct rdmany_qp *u = fake_qp(300 + (uint32_t)k, l, k != 4, &rdmany_dev_ops);

				u->init.qp_type = k == 0 ? IBV_QPT_RC : k == 2 ? IBV_QPT_UD : IBV_QPT_UC;
				u->loop = k == 3;
				u->next = ctx->qps;
				ctx->qps = u;
			}
			__atomic_store_n(&l->qps, 2, __ATOMIC_RELEASE);
			rdmany_ctx_forget_left(ctx);
			rdmany_link_lost_hook("c9", why);
			_exit(0);
		}
		if (g_link_qps >= 0) {
			struct rdmany_link *l = rdmany_links_get(g_links, G_NLINKS, "c9", "rdmany9 (a test)");

			if (!l)
				_exit(2);
			__atomic_store_n(&l->qps, g_link_qps, __ATOMIC_RELEASE);
			/* the marked ones counted as the provider counts them: a twin on the link, then the mark */
			for (int k = 0; k < g_link_rs_qps; k++)
				if (rdmanydv_qp_reads_status(&fake_qp(100 + (uint32_t)k, l, 1, &rdmany_dev_ops)->ibv_qp))
					_exit(3);
			if (__atomic_load_n(&l->rs_qps, __ATOMIC_ACQUIRE) != g_link_rs_qps)
				_exit(4);
			/* then marked queue pairs the link's count of queue pairs leaves out: what they do to its count of
			 * readers is what the loss looks at below */
			for (int k = 0; k < g_link_uncounted; k++) {
				struct rdmany_qp *u = fake_qp(200 + (uint32_t)k, l, 1, &rdmany_dev_ops);

				if (k % 2)
					u->loop = 1;
				else
					u->init.qp_type = IBV_QPT_UD;
				if (rdmanydv_qp_reads_status(&u->ibv_qp))
					_exit(3);
			}
			rdmany_link_lost_hook("c9", why);
			_exit(0);
		}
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
	/* a queue pair whose owner reads its statuses (rdmanydv_qp_reads_status; section 25): an error, not a stop, under
	 * the default; an explicit RDMANY_ON_LINK_LOSS holds for it as for any */
	CHECK(rdmanydv_qp_reads_status(&fake_qp(30, NULL, 0, NULL)->ibv_qp) == EINVAL,
	      "a queue pair of another provider is refused");
	CHECK(rdmanydv_qp_reads_status(NULL) == EINVAL, "no queue pair is refused");
	g_mark = 1;
	run_case(NULL, 17, 4242, 400, "nothing was heard from its peer", &o);
	CHECK(returned(&o), "a queue pair whose owner reads its statuses, the default: the process was stopped "
	      "(status 0x%x): %s", o.status, o.err);
	CHECK(strstr(o.err, "rdmany: queue pair 17, toward queue pair 4242: nothing was heard from its peer in 400 ms.\n"
		  "rdmany: its owner reads its statuses (rdmanydv_qp_reads_status): it goes to the error state, its "
		  "requests complete with errors, and the process goes on (RDMANY_ON_LINK_LOSS=abort would stop it).\n") != NULL,
	      "a queue pair whose owner reads its statuses: the message is not the policy's; it reads:\n%s", o.err);
	expect_stop("abort", 17, 4242, 400, "nothing was heard from its peer", never_line);
	run_case("error", 17, 4242, 400, "nothing was heard from its peer", &o);
	CHECK(returned(&o) && o.err[0] == '\0', "a queue pair whose owner reads its statuses, RDMANY_ON_LINK_LOSS=error: "
	      "status 0x%x: %s", o.status, o.err);
	g_mark = 0;
	/* a lost link: no stop when the owners of every queue pair on it read their statuses */
	g_link_qps = 1;
	g_link_rs_qps = 1;
	run_case(NULL, 0, 0, 0, "the peer was silent for 5000 ms", &o);
	CHECK(returned(&o) && strstr(o.err, "rdmany: rdmany9 (a test): the link is lost: the peer was silent for 5000 ms.\n"
				   "rdmany: the owner of its 1 queue pair reads its statuses (rdmanydv_qp_reads_status): "
				   "it goes to the error state") != NULL,
	      "a lost link whose queue pairs' owners read their statuses: status 0x%x: %s", o.status, o.err);
	run_case("abort", 0, 0, 0, "the peer was silent for 5000 ms", &o);
	CHECK(stopped(&o), "a lost link whose queue pairs' owners read their statuses, RDMANY_ON_LINK_LOSS=abort: not "
	      "stopped (status 0x%x): %s", o.status, o.err);
	run_case("error", 0, 0, 0, "the peer was silent for 5000 ms", &o);
	CHECK(returned(&o) && o.err[0] == '\0', "a lost link, RDMANY_ON_LINK_LOSS=error: status 0x%x: %s", o.status, o.err);
	g_link_qps = 2;
	run_case(NULL, 0, 0, 0, "the peer was silent for 5000 ms", &o);
	CHECK(stopped(&o) && strstr(o.err, "rdmany: 2 queue pairs of this process were on it, so the process stops here") != NULL,
	      "a lost link with a queue pair whose owner does not read its statuses: not stopped (status 0x%x): %s",
	      o.status, o.err);
	/* link-loss-marked-uncounted: a connected queue pair that reads nothing, beside a marked datagram queue pair (and
	 * then a marked loopback one too), neither of which the link counts among its queue pairs: the loss must still stop
	 * the process (834c5adc; before it the marked ones made the readers' count reach the link's, and it went on) */
	g_link_qps = 1;
	g_link_rs_qps = 0;
	for (int n = 1; n <= 2; n++) {
		g_link_uncounted = n;
		run_case(NULL, 0, 0, 0, "the peer was silent for 5000 ms", &o);
		CHECK(stopped(&o) && strstr(o.err, "rdmany: 1 queue pair of this process was on it, so the process stops here") != NULL,
		      "a lost link with a connected queue pair that reads nothing and %s marked: not stopped (status 0x%x): %s",
		      n == 1 ? "a datagram queue pair" : "a datagram and a loopback queue pair", o.status, o.err);
	}
	g_link_uncounted = 0;
	g_link_qps = -1;
	/* context-end-uncounts: the twins a context's end leaves are out of their link's count, so a later loss of the
	 * link, which carries none of this process's queue pairs any more, stops nothing; with the count left (the
	 * must-fail run) the same loss stops the process for them */
	g_end_case = 1;
	run_case(NULL, 0, 0, 0, "the peer was silent for 5000 ms", &o);
	CHECK(returned(&o) && o.err[0] == '\0', "context-end-uncounts: a loss of a link whose queue pairs were all left at "
	      "a context's end did not go by silently (status 0x%x): %s", o.status, o.err);
	setenv("RDMANY_TEST_END_KEEPS_COUNT", "1", 1);
	run_case(NULL, 0, 0, 0, "the peer was silent for 5000 ms", &o);
	unsetenv("RDMANY_TEST_END_KEEPS_COUNT");
	CHECK(stopped(&o) && strstr(o.err, "rdmany: 2 queue pairs of this process were on it, so the process stops here") != NULL,
	      "context-end-uncounts, must fail with RDMANY_TEST_END_KEEPS_COUNT=1: the twins left counted, the loss must "
	      "stop the process for them (status 0x%x): %s", o.status, o.err);
	g_end_case = 0;
	/* pass-close: a link closed by a thread that holds a context's lock, while the link's helper has the glue's event to
	 * raise: the close ends, the event stays due and a later pass takes it; with the pass waiting for that lock (the
	 * must-fail run) the close waits for ever, and the child's bound says so */
	g_pass_case = 1;
	run_case("error", 0, 0, 0, "", &o);
	CHECK(returned(&o) && o.err[0] == '\0', "pass-close: status 0x%x: %s", o.status, o.err);
	setenv("RDMANY_TEST_PASS_WAITS", "1", 1);
	run_case("error", 0, 0, 0, "", &o);
	unsetenv("RDMANY_TEST_PASS_WAITS");
	CHECK(WIFEXITED(o.status) && WEXITSTATUS(o.status) == 7 &&
	      strstr(o.err, "FAIL pass-close: the link's close waited 3000 ms for its helper") != NULL,
	      "pass-close, must fail with RDMANY_TEST_PASS_WAITS=1: the close must wait past its bound (status 0x%x): %s",
	      o.status, o.err);
	g_pass_case = 0;
	/* two queue pairs of two devices with one number (numbers are unique on a device only), both marked: the one
	 * that goes takes its own entry, and the other keeps reading its statuses */
	{
		struct rdmany_qp *a = fake_qp(0x2a0005, NULL, 0, &rdmany_dev_ops), *b = fake_qp(0x2a0005, NULL, 0, &rdmany_dev_ops);

		CHECK(!rdmanydv_qp_reads_status(&a->ibv_qp) && !rdmanydv_qp_reads_status(&b->ibv_qp), "marked");
		rdmany_rs_forget(a);
		CHECK(rdmany_qp_reads(0x2a0005), "the other device's queue pair of the same number lost its mark when the "
		      "first went");
		rdmany_rs_forget(b);
		CHECK(!rdmany_qp_reads(0x2a0005), "the number reads as marked after both went");
	}
	/* a reliable message lost beyond its queue pair's retry count while the link went on (stage R2), as the engine
	 * says it (verbs_front.c, rc_retries_failed): no wait */
	expect_stop(NULL, 20, 9, 0, "a message it sent was not taken: the link reported frames of its messages lost more "
		    "than 3 times in a row (its retry count), while the link went on", "rdmany: queue pair 20, toward queue "
		    "pair 9: a message it sent was not taken: the link reported frames of its messages lost more than 3 times "
		    "in a row (its retry count), while the link went on.\n");
	run_case("error", 20, 9, 0, "a message it sent was not taken: the link reported frames of its messages lost more "
		 "than 3 times in a row (its retry count), while the link went on", &o);
	CHECK(returned(&o) && o.err[0] == '\0', "RDMANY_ON_LINK_LOSS=error, a message lost beyond its retry count: status 0x%x: %s",
	      o.status, o.err);
	/* rdmanydv_set_join_devs: validation, order preservation, RDMANY_JOIN=off, and EBUSY once bound */
	{
		struct rdmany_qp *q = fake_qp(1, NULL, 0, &rdmany_dev_ops);
		struct rdmany_qp *other = fake_qp(2, NULL, 0, NULL);
		struct rdmany_context *c = to_rctx(q->ibv_qp.context);
		struct rdmany_trunk dummy_trunk;
		const char *devs2[] = { "rdmany1", "rdmany0" };
		const char *devs1[] = { "rdmany2" };

		pthread_mutex_init(&c->lock, NULL);
		CHECK(rdmanydv_set_join_devs(NULL, devs2, 2) == EINVAL, "NULL ctx refused");
		CHECK(rdmanydv_set_join_devs(other->ibv_qp.context, devs2, 2) == EINVAL, "other provider ctx refused");
		CHECK(rdmanydv_set_join_devs(q->ibv_qp.context, devs2, 0) == EINVAL, "n=0 refused");
		CHECK(rdmanydv_set_join_devs(q->ibv_qp.context, devs2, RDMANY_JOIN_MAX + 1) == EINVAL, "n>max refused");
		setenv("RDMANY_JOIN", "off", 1);
		CHECK(rdmanydv_set_join_devs(q->ibv_qp.context, devs2, 2) == 0 && c->ctx_join.n == 0,
		      "RDMANY_JOIN=off ignores multi-cable join");
		CHECK(rdmanydv_set_join_devs(q->ibv_qp.context, devs1, 1) == 0 && c->ctx_join.n == 1 &&
		      !strcmp(c->ctx_join.member[0], "rdmany2"), "n=1 single device allowed even with RDMANY_JOIN=off");
		unsetenv("RDMANY_JOIN");
		CHECK(rdmanydv_set_join_devs(q->ibv_qp.context, devs2, 2) == 0 && c->ctx_join.n == 2 &&
		      !strcmp(c->ctx_join.member[0], "rdmany1") && !strcmp(c->ctx_join.member[1], "rdmany0") &&
		      !strcmp(c->ctx_join.label, "rdmany1+rdmany0"), "exact order stored");
		memset(&dummy_trunk, 0, sizeof(dummy_trunk));
		c->trunk = &dummy_trunk;
		CHECK(rdmanydv_set_join_devs(q->ibv_qp.context, devs1, 1) == EBUSY, "bound ctx returns EBUSY");
		c->trunk = NULL;
	}
	printf("policy: %d checks, %d failed\n", g_checks, g_failed);
	return g_failed != 0;
}
