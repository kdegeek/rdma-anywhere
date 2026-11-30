// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * test_armed - the device path's armed flag (include/tb_link_linux_dev.h) between the thread that arms a cable (the
 * glue's, at a queue pair's ready-to-receive) and a thread that sends (an application thread, or the cable's helper
 * thread): no paths command and no frame before the flag is seen, and what the arming thread wrote before the flag
 * is seen by the sender once it sees the flag.
 *
 * tb_link_linux.c is included whole, with RDMANY_TB_RC, and its rc_post is driven over a fake command (no device,
 * no kernel module). Built plain and under ThreadSanitizer (make check); run many rounds. With the flag a volatile
 * int, read plainly, ThreadSanitizer reported the read against the arming store and the configuration written
 * before the flag against its read in the paths command: nothing ordered them (on arm64 the sender could act on
 * the flag and still read the configuration as it was before).
 */
#include "tb_link_linux.c"

#define ROUNDS 2000

static int g_config;                    /* written by the arming thread before the flag, plainly */
static _Atomic int g_paths, g_posts, g_bad;

/* The device's command, as the glue's rdmany_cmd_cb would pass it on: the paths command checks that the
 * configuration written before the flag is there. */
static int fake_cmd(void *ctx, const void *in, size_t inlen, void *out, size_t outlen)
{
	const struct rdmany_tb_cmd_hdr *h = in;

	(void)ctx;
	(void)inlen;
	(void)out;
	(void)outlen;
	if (h->cmd == RDMANY_TB_CMD_PATHS) {
		if (g_config != 1)
			g_bad++;
		g_paths++;
	} else if (h->cmd == RDMANY_TB_CMD_POST) {
		g_posts++;
	}
	return 0;
}

struct round {
	struct rdmany_link_tb_linux_dev rc;
	struct tbx x;
	pthread_barrier_t go;
};

static void *armer(void *arg)
{
	struct round *r = arg;

	pthread_barrier_wait(&r->go);
	g_config = 1;
	/* as rdmany_sys_cable_arm stores it (gcc takes the builtin on the field whether it is volatile or atomic) */
	__atomic_store_n(&r->rc.armed, 1, __ATOMIC_RELEASE);
	return NULL;
}

static void *sender(void *arg)
{
	struct round *r = arg;
	struct rdmany_tb_post p;
	unsigned spins = 0;
	int rc;

	memset(&p, 0, sizeof(p));
	p.ring = RDMANY_TB_RING_TX;
	pthread_barrier_wait(&r->go);
	while ((rc = rc_post(&r->x, &p)) == -EAGAIN)
		if (++spins > 100000000u)
			break;
	if (rc != 0)
		g_bad++;
	return NULL;
}

int main(void)
{
	for (int i = 0; i < ROUNDS; i++) {
		struct round *r = calloc(1, sizeof(*r));
		pthread_t a, s;

		if (!r)
			return 1;
		g_config = 0;
		r->rc.cmd = fake_cmd;
		r->x.rc = &r->rc;
		r->x.lane = 1;
		snprintf(r->x.l.spec, sizeof(r->x.l.spec), "rc:test");
		pthread_barrier_init(&r->go, NULL, 2);
		pthread_create(&s, NULL, sender, r);
		pthread_create(&a, NULL, armer, r);
		pthread_join(s, NULL);
		pthread_join(a, NULL);
		pthread_barrier_destroy(&r->go);
		free(r);
	}
	printf("test_armed: %d rounds, %d paths commands, %d posts, %d bad\n", ROUNDS, g_paths, g_posts, g_bad);
	if (g_bad || g_paths != ROUNDS || g_posts != ROUNDS) {
		printf("test_armed: FAILED\n");
		return 1;
	}
	printf("test_armed: ok\n");
	return 0;
}
