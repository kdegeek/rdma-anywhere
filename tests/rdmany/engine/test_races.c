// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * test_races - the engine's state that several threads of one process touch, stressed on the simulation backend
 * (one process, no peer needed).
 *
 * Each part checks what a plain build can see. The races themselves are ThreadSanitizer's to find: `make races`
 * builds this test again with -fsanitize=thread over the library's sources (test_races_tsan) and runs it with
 * halt_on_error, so that any report fails it. Against the library before the fixes (rdmany-engine-next at 71e8d95):
 *   calibration  eight threads ask for the profile's tick length at once (rdmany_prof_ns_per_tick): its first callers
 *                measured it into a plain static that the others read meanwhile. Seven of the eight threads got a
 *                value of their own (a plain failure), and ThreadSanitizer reported the static
 *   devices      a glue's device is opened and closed on one thread while another deletes it (rdmany_verbs_device_add,
 *                ibv_open_device, ibv_close_device, rdmany_verbs_device_del): the deletion read the open count under the
 *                table's lock only, and an open read the backend without looking whether the entry was freed.
 *                Checked here: an open after the deletion fails with ENODEV (before, it opened a node with no
 *                backend and crashed), and the table gives the entry out again
 *   profile      eight threads poll one completion queue at once with RDMANY_PROF=1: the verbs profile's switch
 *                was read and written plainly by its first callers (two could register the report twice) and its
 *                sums were plain additions (five reports)
 *   helper       a link's helper thread asked to stop during its nap runs no further pass (backend_link.c, tb_helper):
 *                a pass runs a glue's hooks (rdmany_link_pass_hook), which may wait for a lock the thread closing the
 *                link holds while that thread waits for the helper (tb_close). A loop link (link_loop.c) with a
 *                helper period of 200 ms is closed 20 ms after a pass, the helper in its nap. Before the helper
 *                looked at its stop again after its nap, it ran one more pass: "a helper asked to stop during its
 *                nap ran 1 more pass(es)"
 * RDMANY_TEST_DIR: where the simulated fabric goes (default /dev/shm, else /tmp); removed at the end.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <ftw.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <infiniband/verbs.h>

#ifdef __APPLE__
/* macOS has no pthread barriers: a minimal one over a mutex and a condition variable, for this test's start lines */
typedef struct {
	pthread_mutex_t m;
	pthread_cond_t c;
	unsigned n, waiting, round;
} test_barrier_t;
#define pthread_barrier_t test_barrier_t
#define pthread_barrier_init test_barrier_init
#define pthread_barrier_wait test_barrier_wait
#define pthread_barrier_destroy test_barrier_destroy
static int test_barrier_init(test_barrier_t *b, const void *attr, unsigned n)
{
	(void)attr;
	b->n = n;
	b->waiting = b->round = 0;
	pthread_mutex_init(&b->m, NULL);
	return pthread_cond_init(&b->c, NULL);
}
static int test_barrier_wait(test_barrier_t *b)
{
	pthread_mutex_lock(&b->m);
	unsigned round = b->round;
	if (++b->waiting == b->n) {
		b->waiting = 0;
		b->round++;
		pthread_cond_broadcast(&b->c);
	} else {
		while (round == b->round)
			pthread_cond_wait(&b->c, &b->m);
	}
	pthread_mutex_unlock(&b->m);
	return 0;
}
static int test_barrier_destroy(test_barrier_t *b)
{
	pthread_cond_destroy(&b->c);
	return pthread_mutex_destroy(&b->m);
}
#endif

#include "rdmany/backend.h"
#include "rdmany/glue.h"
#include "rdmany/transport.h"

#define NTHREADS 8

static _Atomic int failures;
#define EXPECT(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static pthread_barrier_t g_start;

/* ---- calibration ---------------------------------------------------------------------------------------- */

static void *calib_thread(void *arg)
{
	double *out = arg;

	pthread_barrier_wait(&g_start);
	*out = rdmany_prof_ns_per_tick();
	return NULL;
}

static void part_calibration(void)
{
	pthread_t th[NTHREADS];
	double v[NTHREADS];

	pthread_barrier_init(&g_start, NULL, NTHREADS);
	for (int i = 0; i < NTHREADS; i++)
		pthread_create(&th[i], NULL, calib_thread, &v[i]);
	for (int i = 0; i < NTHREADS; i++)
		pthread_join(th[i], NULL);
	pthread_barrier_destroy(&g_start);
	for (int i = 0; i < NTHREADS; i++) {
		EXPECT(v[i] > 0.0);
		EXPECT(v[i] == v[0]);           /* measured once: every caller has the same value */
	}
	printf("calibration: %d threads, %.4f ns per tick\n", NTHREADS, v[0]);
}

/* ---- devices -------------------------------------------------------------------------------------------- */

#define DEV_ROUNDS 150

static struct ibv_device *_Atomic g_dev;        /* the device as last added */
static _Atomic int g_dev_done;
static int g_reopened, g_refused;

static void *dev_opener(void *arg)
{
	(void)arg;
	pthread_barrier_wait(&g_start);
	for (int i = 0; i < DEV_ROUNDS; i++) {
		struct ibv_device *dev = atomic_load(&g_dev);
		struct ibv_context *ctx = ibv_open_device(dev);

		if (!ctx) {
			/* deleted by the other thread meanwhile: the open must say so, and the table give the entry out
			 * again */
			EXPECT(errno == ENODEV);
			g_refused++;
			dev = rdmany_verbs_device_add(&rdmany_backend_shm, "1", "races0");
			EXPECT(dev != NULL);
			if (!dev)
				break;
			atomic_store(&g_dev, dev);
			g_reopened++;
			continue;
		}
		ibv_close_device(ctx);
	}
	atomic_store(&g_dev_done, 1);
	return NULL;
}

static void *dev_deleter(void *arg)
{
	(void)arg;
	pthread_barrier_wait(&g_start);
	while (!atomic_load(&g_dev_done)) {
		rdmany_verbs_device_del(atomic_load(&g_dev));
		usleep(200);
	}
	return NULL;
}

static void part_devices(void)
{
	pthread_t a, b;
	struct ibv_device *dev = rdmany_verbs_device_add(&rdmany_backend_shm, "1", "races0");

	EXPECT(dev != NULL);
	if (!dev)
		return;
	atomic_store(&g_dev, dev);
	pthread_barrier_init(&g_start, NULL, 2);
	pthread_create(&a, NULL, dev_opener, NULL);
	pthread_create(&b, NULL, dev_deleter, NULL);
	pthread_join(a, NULL);
	pthread_join(b, NULL);
	pthread_barrier_destroy(&g_start);
	rdmany_verbs_device_del(atomic_load(&g_dev));
	printf("devices: %d opens and closes against deletions, %d refused after a deletion (ENODEV), %d added again\n",
	       DEV_ROUNDS, g_refused, g_reopened);
}

/* ---- profile -------------------------------------------------------------------------------------------- */

#define POLLS 20000

static struct ibv_cq *g_cq;

static void *poll_thread(void *arg)
{
	struct ibv_wc wc[4];

	(void)arg;
	pthread_barrier_wait(&g_start);
	for (int i = 0; i < POLLS; i++)
		EXPECT(ibv_poll_cq(g_cq, 4, wc) == 0);
	return NULL;
}

static void part_profile(void)
{
	struct ibv_device *dev = rdmany_verbs_device_add(&rdmany_backend_shm, "1", "races1");
	struct ibv_context *ctx = dev ? ibv_open_device(dev) : NULL;
	pthread_t th[NTHREADS];

	EXPECT(ctx != NULL);
	if (!ctx)
		return;
	g_cq = ibv_create_cq(ctx, 16, NULL, NULL, 0);
	EXPECT(g_cq != NULL);
	if (g_cq) {
		pthread_barrier_init(&g_start, NULL, NTHREADS);
		for (int i = 0; i < NTHREADS; i++)
			pthread_create(&th[i], NULL, poll_thread, NULL);
		for (int i = 0; i < NTHREADS; i++)
			pthread_join(th[i], NULL);
		pthread_barrier_destroy(&g_start);
		ibv_destroy_cq(g_cq);
	}
	ibv_close_device(ctx);
	rdmany_verbs_device_del(dev);
	printf("profile: %d threads polled one queue %d times each (the verbs profile's line follows at exit, once)\n",
	       NTHREADS, POLLS);
}

/* ---- helper --------------------------------------------------------------------------------------------- */

#define HELPER_SPEC	"loop:1:9"
static _Atomic int g_hp_passes, g_hp_closing, g_hp_late;

static void helper_pass(const char *spec)
{
	if (strcmp(spec, HELPER_SPEC))
		return;
	if (atomic_load(&g_hp_closing))
		atomic_fetch_add(&g_hp_late, 1);
	atomic_fetch_add(&g_hp_passes, 1);
}

static void part_helper(void)
{
	struct ibv_device *dev;
	struct ibv_context *ctx;
	int seen, waited = 0;

	setenv("RDMANY_TB_HELPER_US", "200000", 1);    /* read at the link's open */
	dev = rdmany_verbs_device_add(&rdmany_backend_tbloop, HELPER_SPEC, "races-helper");
	EXPECT(dev != NULL);
	if (!dev)
		goto out;
	rdmany_link_pass_hook = helper_pass;
	ctx = ibv_open_device(dev);
	EXPECT(ctx != NULL);
	if (!ctx)
		goto out;
	while (!atomic_load(&g_hp_passes) && waited++ < 200)
		usleep(10000);
	EXPECT(atomic_load(&g_hp_passes) > 0);
	seen = atomic_load(&g_hp_passes);
	usleep(20000);                                  /* that pass is over: the helper is in its nap of 200 ms */
	EXPECT(atomic_load(&g_hp_passes) == seen);
	atomic_store(&g_hp_closing, 1);
	ibv_close_device(ctx);                          /* the link's close waits for the helper to end */
	if (atomic_load(&g_hp_late)) {
		printf("FAIL %s:%d: a helper asked to stop during its nap ran %d more pass(es)\n", __FILE__, __LINE__,
		       atomic_load(&g_hp_late));
		failures++;
	}
	printf("helper: %d pass(es) before the close, %d after it\n", seen, atomic_load(&g_hp_late));
out:
	rdmany_link_pass_hook = NULL;
	if (dev)
		rdmany_verbs_device_del(dev);
	unsetenv("RDMANY_TB_HELPER_US");
}

static int rm_entry(const char *path, const struct stat *sb, int flag, struct FTW *ftw)
{
	(void)sb;
	(void)flag;
	(void)ftw;
	return remove(path);
}

int main(int argc, char **argv)
{
	const char *base = getenv("RDMANY_TEST_DIR");
	char dir[256], sim[300];
	const char *only = argc > 1 ? argv[1] : NULL;

	if (!base || !*base)
		base = access("/dev/shm", W_OK) ? "/tmp" : "/dev/shm";
	snprintf(dir, sizeof(dir), "%s/rdmany-races-%d", base, (int)getpid());
	snprintf(sim, sizeof(sim), "%s:1,2", dir);
	setenv("RDMANY_SIM", sim, 1);
	setenv("RDMANY_PROF", "1", 1);         /* the profile part's switch; the others do not look at it */
	if (!only || !strcmp(only, "calibration"))
		part_calibration();
	if (!only || !strcmp(only, "devices"))
		part_devices();
	if (!only || !strcmp(only, "profile"))
		part_profile();
	if (!only || !strcmp(only, "helper"))
		part_helper();
	nftw(dir, rm_entry, 8, FTW_DEPTH | FTW_PHYS);
	printf(failures ? "test_races: %d check(s) FAILED\n" : "test_races: all checks ok\n", failures);
	return failures ? 1 : 0;
}
