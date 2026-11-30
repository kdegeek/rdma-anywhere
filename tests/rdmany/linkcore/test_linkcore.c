// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * test_core.c - the link core of rdmany_tb (kernel/linux/rdmany_tb/core.c)
 * run in user space over the software cable, which here also plays a router
 * that queues frames toward an end with no path and stops for good if a path
 * is deactivated over pending frames ("hazard": the fault met on one family
 * of controllers).
 *
 * What every scenario asserts at its end, besides its own points: no path
 * was deactivated over pending frames unless root forced it, and no hazard
 * controller is stuck.
 */
#include "linkcore.h"
#include "hw_soft.h"

int kshim_quiet = 1, kshim_warns, kshim_infos;
char kshim_lines[KSHIM_LINES][1024];
unsigned int kshim_nlines;
const char *kshim_watch;
unsigned int kshim_watched;
static int failures, checks;
static unsigned int next_id = 1, zaps, zaps_all, port_events, port_downs, janitor_arms;
static u64 model_now;			/* the model's clock: only a test moves it */
unsigned int lcore_lost_teardown_ms = 30000;
unsigned int lcore_stuck_ms = 2000;
unsigned int lcore_stall_ms = 2000;
int lcore_restart_tx = -1;		/* as the module: auto, each position its own */
int lcore_keep_one = -1;			/* the same */
unsigned int lcore_auto_reset;		/* as the module: off */

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; \
	fprintf(stderr, "FAIL %s:%d: ", __func__, __LINE__); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* how many of the log's last `n` lines (at most KSHIM_LINES) hold `s` */
static unsigned int said(const char *s, unsigned int n)
{
	unsigned int i, found = 0;

	for (i = 1; i <= n && i <= kshim_nlines && i <= KSHIM_LINES; i++)
		if (strstr(kshim_lines[(kshim_nlines - i) % KSHIM_LINES], s))
			found++;
	return found;
}

void *lcore_env_page_alloc(void) { return calloc(1, 4096); }
void lcore_env_page_free(void *p) { free(p); }
void lcore_env_janitor_arm(struct lcore_pos *pos, unsigned int ms) { (void)pos; (void)ms; janitor_arms++; }
void lcore_env_lane_zap(struct lcore_lane *ln, bool all) { (void)ln; if (all) zaps_all++; else zaps++; }
void lcore_env_port_event(struct lcore_pos *pos, bool up) { (void)pos; port_events++; if (!up) port_downs++; }
unsigned int lcore_env_lane_id_get(void) { return next_id++; }
void lcore_env_lane_id_put(unsigned int id) { (void)id; }
u64 lcore_env_now_ms(void) { return model_now; }

/*
 * The automatic reset's environment: the reset work is the test's to run (reset_run()); its arming
 * is counted. The users of a position's front end are a test's number (model_users at
 * model_users_pos); a request (policy 1) is counted and kept.
 */
static unsigned int reset_arms, model_users, uevents;
static struct lcore_pos *model_users_pos;
static char uevent_last[160];

void lcore_env_reset_arm(struct lcore_ctl *ctl, unsigned int ms) { (void)ctl; (void)ms; reset_arms++; }
unsigned int lcore_env_users(struct lcore_pos *pos) { return pos == model_users_pos ? model_users : 0; }
bool lcore_env_reset_uevent(struct lcore_pos *pos, const char *function, const char *reading, char *dev,
			  size_t len)
{
	uevents++;
	snprintf(uevent_last, sizeof(uevent_last), "RDMANY_RESET_REQUEST=%s RDMANY_RESET_READING=%s",
		 function, reading);
	snprintf(dev, len, "rdmany%u", pos->index);
	return true;
}

/* the fake controller's unbind and bind (hw_soft.c), as the kernel's glue does them, no device */
void soft_env_unbind(struct soft_pos *sp)
{
	lcore_pos_destroy(&sp->pos);
}

int soft_env_bind(struct soft_pos *sp)
{
	mutex_lock(&sp->pos.lock);
	sp->pos.dead = false;
	mutex_unlock(&sp->pos.lock);
	lcore_pos_attach(&sp->pos, &sp->ctl);
	return 0;
}

/*
 * A step run once, inside the software cable's next kick (a ring started, a path enabled, an
 * index written): what another CPU does in that instant, between the back end's call and the
 * rest of the core's.
 */
static void (*kick_step)(void *arg);
static void *kick_arg;

void soft_env_kick(struct soft_pos *sp)
{
	void (*step)(void *arg) = kick_step;

	(void)sp;
	kick_step = NULL;
	if (step)
		step(kick_arg);
}

struct end {
	struct soft_pos sp;
	struct lcore_lane *ln;
};

/* amd: queues toward an end with no path, the hazard, never sends first, keeps a drained lane, and may
 * not be deactivated over pending frames even when the peer does not come back; and, as hw_tb.c's
 * policy by controller gives the AMD routers, its kept lanes' transmit rings may be enabled anew at
 * their adoption (restart_tx), and of one owner's lanes only the lowest is kept (keep_one)
 */
static void pair(struct end *a, struct end *b, bool amd_a, bool amd_b)
{
	memset(a, 0, sizeof(*a));
	memset(b, 0, sizeof(*b));
	soft_pos_setup(&a->sp, &b->sp, 0);
	soft_pos_setup(&b->sp, &a->sp, 1);
	a->sp.pos.present = b->sp.pos.present = true;
	if (amd_a) {
		a->sp.drop_no_path = false;
		a->sp.hazard = true;
		a->sp.pos.keep_paths = true;
		a->sp.pos.send_first = false;
		a->sp.pos.drop_pending = false;
		a->sp.pos.restart_tx = true;
		a->sp.pos.keep_one = true;
	}
	if (amd_b) {
		b->sp.drop_no_path = false;
		b->sp.hazard = true;
		b->sp.pos.keep_paths = true;
		b->sp.pos.send_first = false;
		b->sp.pos.drop_pending = false;
		b->sp.pos.restart_tx = true;
		b->sp.pos.keep_one = true;
	}
}

static void spin(struct end *a, struct end *b, int rounds)
{
	while (rounds--) {
		soft_pump(&a->sp);
		lcore_pos_janitor(&a->sp.pos);
		lcore_pos_janitor(&b->sp.pos);
	}
}

static int post_rx_all(struct lcore_lane *ln)
{
	struct rdmany_tb_post_entry e[RDMANY_TB_POST_MAX];
	u32 slot = 0, left = ln->ring_size - 1;
	int ret = 0;

	while (left && !ret) {
		u32 n = min(left, RDMANY_TB_POST_MAX), i;

		for (i = 0; i < n; i++) {
			e[i].slot = slot++;
			e[i].word = 0;
		}
		ret = lcore_post(ln, RDMANY_TB_RING_RX, n, e);
		left -= n;
	}
	return ret;
}

static int open_lane(struct end *e, void *owner, bool *adopted)
{
	struct rdmany_tb_claim rq = { .ring_size = 64 };
	bool ad;
	int ret = lcore_claim(&e->sp.pos, &rq, owner, false, &e->ln, &ad);

	if (adopted)
		*adopted = ad;
	if (ret)
		return ret;
	ret = lcore_start(e->ln);
	if (!ret && !ad)
		ret = post_rx_all(e->ln);
	if (!ret)
		ret = lcore_paths(e->ln);
	return ret;
}

/*
 * A fresh lane whose receive ring gets one descriptor, the least the core takes before the paths
 * (R4): once a frame has filled it, the lane takes nothing more until it posts again.
 */
static int lane_one_rx(struct lcore_pos *pos, const struct rdmany_tb_claim *rq, void *owner,
		       struct lcore_lane **out)
{
	struct rdmany_tb_post_entry one = { .slot = 0, .word = 0 };
	bool ad;
	int ret = lcore_claim(pos, rq, owner, false, out, &ad);

	if (!ret && ad)
		ret = -EEXIST;
	if (!ret)
		ret = lcore_start(*out);
	if (!ret)
		ret = lcore_post(*out, RDMANY_TB_RING_RX, 1, &one);
	if (!ret)
		ret = lcore_paths(*out);
	return ret;
}

static int send1(struct lcore_lane *ln, u32 slot)
{
	struct rdmany_tb_post_entry e = { .slot = slot,
		.word = 64 | (1u << RDMANY_TB_D_SOF_SHIFT) | (2u << RDMANY_TB_D_EOF_SHIFT) };

	return lcore_post(ln, RDMANY_TB_RING_TX, 1, &e);
}

static u32 state(struct lcore_lane *ln)
{
	struct rdmany_tb_lane_info i;

	lcore_heard(ln);
	lcore_info(ln, &i);
	return i.state;
}

static void no_harm(struct end *a, struct end *b, unsigned long forced)
{
	CHECK(a->sp.paths_off_over_pending + b->sp.paths_off_over_pending == forced,
	      "paths deactivated over pending frames: %lu and %lu, expected %lu in all",
	      a->sp.paths_off_over_pending, b->sp.paths_off_over_pending, forced);
	if (!forced)
		CHECK(!a->sp.stuck && !b->sp.stuck, "a controller is stuck");
	CHECK(a->sp.stops_over_pending + b->sp.stops_over_pending == forced,
	      "rings stopped over pending frames: %lu and %lu", a->sp.stops_over_pending, b->sp.stops_over_pending);
}

/* the end of a scenario: what the module's unload does (lanes kept or parked go here) */
static void fini(struct end *a, struct end *b)
{
	lcore_pos_destroy(&a->sp.pos);
	lcore_pos_destroy(&b->sp.pos);
}

/* Both ends come up, exchange one frame each, and only then may drive their rings themselves. */
static void t_hello(void)
{
	struct end a, b;
	int i;

	pair(&a, &b, false, false);
	CHECK(open_lane(&a, &a, NULL) == 0, "open a");
	CHECK(state(a.ln) == RDMANY_TB_ST_QUIET, "a is not quiet: %u", state(a.ln));
	CHECK(lcore_unlock(a.ln, RDMANY_TB_UNLOCKED_DESC) == -ENOTCONN, "a quiet lane was unlocked");
	CHECK(send1(a.ln, 0) == 0, "first frame refused");
	CHECK(send1(a.ln, 1) == -EAGAIN, "a second frame was taken while quiet");
	spin(&a, &b, 2);			/* b holds no path: this kind of router drops the frame */
	CHECK(a.sp.dropped == 1, "dropped %lu", a.sp.dropped);
	CHECK(open_lane(&b, &b, NULL) == 0, "open b");
	CHECK(send1(a.ln, 1) == 0, "a probe after the first one left was refused");
	spin(&a, &b, 2);
	CHECK(state(b.ln) == RDMANY_TB_ST_HEARD, "b has not heard: %u", state(b.ln));
	CHECK(state(a.ln) == RDMANY_TB_ST_QUIET, "a heard without a frame");
	CHECK(send1(b.ln, 0) == 0, "b's answer refused");
	spin(&a, &b, 2);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD, "a has not heard: %u", state(a.ln));
	for (i = 0; i < 20; i++)
		CHECK(send1(a.ln, 2 + i) == 0, "a heard lane refused frame %d", i);
	CHECK(lcore_unlock(a.ln, RDMANY_TB_UNLOCKED_REGS) == -EINVAL, "the registers before the descriptors");
	CHECK(lcore_unlock(a.ln, RDMANY_TB_UNLOCKED_DESC) == 0, "unlock");
	CHECK(lcore_unlock(a.ln, RDMANY_TB_UNLOCKED_REGS) == 0, "unlock of the registers");
	CHECK(send1(a.ln, 30) == -EPERM, "the kernel wrote a descriptor of a ring the process drives");
	CHECK(lcore_kick(a.ln, RDMANY_TB_RING_TX, a.ln->ktx.head) == 0, "kick");
	CHECK(lcore_kick(b.ln, RDMANY_TB_RING_TX, 0) == -EPERM, "kick without the key");
	spin(&a, &b, 2);
	CHECK(b.sp.delivered + a.sp.delivered == 22, "delivered %lu", a.sp.delivered + b.sp.delivered);
	lcore_release(a.ln);
	lcore_release(b.ln);
	spin(&a, &b, 3);
	CHECK(list_empty(&a.sp.pos.lanes) && list_empty(&b.sp.pos.lanes), "lanes left after a clean close");
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* A claim toward a host that runs nothing, on the controller with the hazard. */
static void t_nobody(void)
{
	struct end a, b;
	bool adopted;

	pair(&a, &b, true, false);
	CHECK(open_lane(&a, &a, NULL) == 0, "open");
	CHECK(send1(a.ln, 0) == -ENOTCONN, "an end that may not probe sent a first frame");
	lcore_release(a.ln);
	spin(&a, &b, 3);
	CHECK(!list_empty(&a.sp.pos.lanes), "a drained lane was torn down where paths are to be kept");
	{
		/* a fresh claim: the drained lane goes (nothing pending) and a new one is made */
		struct rdmany_tb_claim rq = { .ring_size = 64 };
		struct lcore_lane *ln;

		CHECK(lcore_claim(&a.sp.pos, &rq, &a, true, &ln, &adopted) == 0 && !adopted, "a claim that never adopts");
		CHECK(lcore_unlock_early(ln, RDMANY_TB_UNLOCKED_DESC) == 0, "the early unlock before the rings");
		CHECK(lcore_start(ln) == 0 && lcore_unlock_early(ln, RDMANY_TB_UNLOCKED_REGS) == -EBUSY,
		      "the early unlock after the rings started");
		lcore_release(ln);
		spin(&a, &b, 2);
		CHECK(list_empty(&a.sp.pos.lanes), "a lane with no path was kept");
		CHECK(open_lane(&a, &a, NULL) == 0, "open again");
		lcore_release(a.ln);
		spin(&a, &b, 3);
	}
	CHECK(open_lane(&a, &a, &adopted) == 0 && adopted, "the kept lane was not adopted");
	CHECK(state(a.ln) == RDMANY_TB_ST_QUIET, "an adopted lane is not quiet");
	/* the other end comes and probes: now this end may speak */
	CHECK(open_lane(&b, &b, NULL) == 0, "open b");
	CHECK(send1(b.ln, 0) == 0, "b's probe");
	spin(&a, &b, 2);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD, "a has not heard");
	CHECK(send1(a.ln, 0) == 0, "a's answer");
	spin(&a, &b, 2);
	lcore_release(b.ln);
	lcore_release(a.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* A frame that came in while nobody owned a kept lane says nothing about now: the other end may have gone
 * since. The next owner of an end that may not send first must hear a frame of its own time. */
static void t_stale(void)
{
	struct end a, b;
	bool adopted;

	pair(&a, &b, true, false);
	CHECK(open_lane(&a, &a, NULL) == 0 && open_lane(&b, &b, NULL) == 0, "open");
	CHECK(send1(b.ln, 0) == 0, "b's probe");
	spin(&a, &b, 2);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD && send1(a.ln, 0) == 0, "a's answer");
	spin(&a, &b, 2);
	CHECK(state(b.ln) == RDMANY_TB_ST_HEARD, "b has not heard");
	lcore_release(a.ln);			/* a's owner leaves: the lane is kept, parked */
	CHECK(send1(b.ln, 1) == 0, "b's frame toward the parked lane");
	soft_pump(&a.sp);			/* it arrives; the sink has not looked yet */
	CHECK(open_lane(&a, &a, &adopted) == 0 && adopted, "the kept lane was not adopted");
	CHECK(state(a.ln) == RDMANY_TB_ST_QUIET, "a frame that came in before the claim counted as heard: %u", state(a.ln));
	CHECK(send1(a.ln, 1) == -ENOTCONN, "an end that may not send first spoke on a frame of before its claim");
	CHECK(send1(b.ln, 2) == 0, "b's next frame");
	spin(&a, &b, 2);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD, "a has not heard a frame of its own time: %u", state(a.ln));
	CHECK(send1(a.ln, 1) == 0, "a's answer after it");
	spin(&a, &b, 2);
	lcore_release(b.ln);
	lcore_release(a.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* inside the enable of a's paths: the peer's queued frame lands, and a post of a's reaps it */
static int race_ret = 1;

static void race_land_and_reap(void *arg)
{
	struct rdmany_tb_post_entry e = { .slot = 0, .word = 0 };
	struct end *a = arg;

	soft_pump(&a->sp);
	race_ret = lcore_post(a->ln, RDMANY_TB_RING_RX, 1, &e);
}

/*
 * A frame that lands while a fresh lane's paths are being enabled, and that a post on another CPU
 * reaps before lcore_paths() is done with the lane, counts: the lane is HEARD at its next promotion
 * point, and an end that may not send first may answer. (With `heard` cleared after the enable,
 * the frame was reaped, so never seen again, and then forgotten: the lane stayed QUIET.)
 */
static void t_heard_at_enable(void)
{
	struct rdmany_tb_claim rq = { .ring_size = 64 };
	struct end a, b;
	bool ad;

	pair(&a, &b, true, false);		/* a may not send first */
	b.sp.drop_no_path = false;		/* b's frame waits for a's paths */
	CHECK(open_lane(&b, &b, NULL) == 0 && send1(b.ln, 0) == 0, "b's probe");
	soft_pump(&b.sp);
	CHECK(lcore_tx_pending(b.ln) == 1, "b's probe is not queued toward a: %u", lcore_tx_pending(b.ln));
	CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &a.ln, &ad) == 0 && !ad && lcore_start(a.ln) == 0 &&
	      post_rx_all(a.ln) == 0, "a's fresh lane, its receive descriptors posted");
	race_ret = 1;
	kick_arg = &a;
	kick_step = race_land_and_reap;
	CHECK(lcore_paths(a.ln) == 0, "a's paths");
	CHECK(!kick_step && race_ret == 0 && a.ln->krx.tail == 1 && !lcore_tx_pending(b.ln),
	      "the probe did not land and was not reaped while the paths were enabled: %d, tail %u",
	      race_ret, a.ln->krx.tail);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD,
	      "the frame reaped while the paths were enabled was forgotten: state %u", state(a.ln));
	CHECK(send1(a.ln, 0) == 0, "a's answer");
	spin(&a, &b, 2);
	CHECK(state(b.ln) == RDMANY_TB_ST_HEARD, "b has not heard");
	lcore_release(a.ln);
	lcore_release(b.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

static struct lcore_lane *lane_of(struct end *e);

/* the process writes a lane's first n receive descriptors itself (trust levels 1 and 2) */
static void rx_write(struct lcore_lane *ln, u32 n)
{
	u32 i;

	for (i = 0; i < n; i++) {
		ln->krx.d[i].addr = soft_hw_ops.slot_addr(ln, false, i);
		ln->krx.d[i].time = 0;
		ln->krx.d[i].word = RDMANY_TB_D_POSTED;
	}
}

#define REFUSED_0 "its paths are refused: no receive descriptor has been posted since its rings started; " \
		  "the receive descriptors must be posted before the paths"
#define REFUSED_12 "its paths are refused: the receive ring's index, which the process writes, has not " \
		   "moved since its rings started; the receive descriptors must be posted before the paths"

/*
 * A fresh lane's paths come after its receive descriptors (R4), at every trust level: refused with
 * EAGAIN, the lane left as it was and one line said, until the kernel has posted one (level 0) or
 * the process has moved the receive ring's index (levels 1 and 2, where it writes the descriptors:
 * by the kick command, or by its mapped doorbell). An adopted lane has its paths and is never
 * refused, even when the kernel posted none of its receive descriptors.
 */
static void t_post_before_paths(void)
{
	struct rdmany_tb_claim rq = { .ring_size = 64 };
	struct rdmany_tb_post_entry e = { .slot = 0, .word = 0 };
	struct end a, b;
	struct lcore_lane *ln;
	bool adopted;
	u32 lvl, start;
	int warns;

	/* level 0: the kernel posts */
	pair(&a, &b, false, false);
	CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &a.ln, &adopted) == 0 && !adopted && lcore_start(a.ln) == 0,
	      "a's fresh lane, its rings started");
	CHECK(send1(a.ln, 0) == -ENOTCONN, "a frame before the paths");
	warns = kshim_warns;
	CHECK(lcore_paths(a.ln) == -EAGAIN, "paths before any receive descriptor");
	CHECK(a.ln->state == RDMANY_TB_ST_RINGS && !a.ln->paths_on && a.ln->rings_on,
	      "the refused lane was touched: state %u", a.ln->state);
	CHECK(kshim_warns == warns + 1 && strstr(kshim_last, REFUSED_0), "the refusal's line: %s", kshim_last);
	CHECK(lcore_paths(a.ln) == -EAGAIN && kshim_warns == warns + 1, "refused again, said again");
	CHECK(open_lane(&b, &b, NULL) == 0 && send1(b.ln, 0) == 0, "b's frame");
	soft_pump(&a.sp);
	CHECK(b.sp.dropped == 1, "a frame reached a lane whose paths were refused");
	CHECK(lcore_post(a.ln, RDMANY_TB_RING_RX, 1, &e) == 0, "one receive descriptor");
	CHECK(lcore_paths(a.ln) == 0 && a.ln->paths_on && state(a.ln) == RDMANY_TB_ST_QUIET &&
	      kshim_warns == warns + 1, "the paths once a receive descriptor is posted");
	CHECK(send1(b.ln, 1) == 0, "b's next frame");
	soft_pump(&a.sp);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD, "it did not land: state %u", state(a.ln));
	lcore_release(a.ln);
	lcore_release(b.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);

	/* levels 1 and 2: the process writes the descriptors and moves the index */
	for (lvl = 1; lvl <= 2; lvl++) {
		u32 bits = RDMANY_TB_UNLOCKED_DESC | (lvl == 2 ? RDMANY_TB_UNLOCKED_REGS : 0);

		pair(&a, &b, false, false);
		CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &a.ln, &adopted) == 0 &&
		      lcore_unlock_early(a.ln, bits) == 0 && lcore_start(a.ln) == 0,
		      "level %u: a fresh lane whose process writes the descriptors", lvl);
		CHECK(lcore_post(a.ln, RDMANY_TB_RING_RX, 1, &e) == -EPERM, "level %u: the kernel posted", lvl);
		warns = kshim_warns;
		CHECK(lcore_paths(a.ln) == -EAGAIN && a.ln->state == RDMANY_TB_ST_RINGS && !a.ln->paths_on,
		      "level %u: paths before the receive index moved", lvl);
		CHECK(kshim_warns == warns + 1 && strstr(kshim_last, REFUSED_12),
		      "level %u: the refusal's line: %s", lvl, kshim_last);
		/* descriptors written, the index written where it was: still nothing given */
		rx_write(a.ln, 8);
		start = a.ln->pos->ops->idx_read(a.ln, false) & 0xFFFF;
		if (lvl == 1)
			CHECK(lcore_kick(a.ln, RDMANY_TB_RING_RX, start) == 0, "a kick that does not move it");
		else
			a.ln->pos->ops->idx_write(a.ln, false, start);
		CHECK(lcore_paths(a.ln) == -EAGAIN && kshim_warns == warns + 1,
		      "level %u: paths with the index where it started, or said again", lvl);
		/* the index moves: by the kick command at level 1, by the mapped doorbell at level 2 */
		if (lvl == 1)
			CHECK(lcore_kick(a.ln, RDMANY_TB_RING_RX, (start + 8) % 64) == 0, "the kick");
		else
			a.ln->pos->ops->idx_write(a.ln, false, (start + 8) % 64);
		CHECK(lcore_paths(a.ln) == 0 && a.ln->paths_on && a.ln->state == RDMANY_TB_ST_QUIET &&
		      kshim_warns == warns + 1, "level %u: the paths once the index moved", lvl);
		CHECK(open_lane(&b, &b, NULL) == 0 && send1(b.ln, 0) == 0, "b's frame");
		soft_pump(&a.sp);
		CHECK((a.ln->krx.d[0].word & RDMANY_TB_D_DONE) && !lcore_tx_pending(b.ln),
		      "level %u: b's frame did not land in a's first descriptor", lvl);
		lcore_release(a.ln);
		lcore_release(b.ln);
		spin(&a, &b, 3);
		no_harm(&a, &b, 0);
		fini(&a, &b);
	}

	/* adopted: its previous owner wrote the receive descriptors itself, the kernel posted none */
	pair(&a, &b, false, false);
	CHECK(lcore_pos_set_keep_paths(&a.sp.pos, true) == 0, "keep_paths");
	CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &a.ln, &adopted) == 0 &&
	      lcore_unlock_early(a.ln, RDMANY_TB_UNLOCKED_DESC) == 0 && lcore_start(a.ln) == 0,
	      "a lane whose process writes the descriptors");
	rx_write(a.ln, 8);
	CHECK(lcore_kick(a.ln, RDMANY_TB_RING_RX, 8) == 0 && lcore_paths(a.ln) == 0, "its index moved, its paths");
	ln = a.ln;
	lcore_release(a.ln);
	CHECK(lane_of(&a) == ln && ln->state == RDMANY_TB_ST_PARKED && !ln->status->rx_posted,
	      "not kept, or a receive descriptor posted by the kernel");
	warns = kshim_warns;
	CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &a.ln, &adopted) == 0 && adopted && a.ln == ln,
	      "not adopted");
	CHECK(lcore_start(a.ln) == 0 && lcore_paths(a.ln) == 0 && a.ln->state == RDMANY_TB_ST_QUIET &&
	      a.ln->paths_on && kshim_warns == warns, "the adopted lane's paths were refused, or a line said");
	lcore_release(a.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* The owner dies with frames queued toward an end that holds no path. */
static void t_owner_killed(void)
{
	struct end a, b;
	bool adopted;
	struct rdmany_tb_lane_info i;
	struct lcore_lane *kept;

	pair(&a, &b, true, false);
	a.sp.pos.send_first = true;		/* so that a frame can be queued at all */
	CHECK(open_lane(&a, &a, NULL) == 0, "open");
	CHECK(send1(a.ln, 0) == 0, "probe");
	spin(&a, &b, 3);
	CHECK(lcore_tx_pending(a.ln) == 1, "the frame is not queued: %u", lcore_tx_pending(a.ln));
	lcore_release(a.ln);			/* what the framework does when the process dies */
	spin(&a, &b, 5);
	CHECK(!list_empty(&a.sp.pos.lanes), "the lane was torn down over a pending frame");
	no_harm(&a, &b, 0);
	/* a new process of another geometry cannot have the hops; of the same geometry it adopts */
	{
		struct rdmany_tb_claim rq = { .ring_size = 128 };
		struct lcore_lane *ln;

		CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &ln, &adopted) == -EBUSY, "other geometry");
	}
	{
		struct rdmany_tb_claim rq = { .ring_size = 64 };
		struct lcore_lane *ln;

		CHECK(lcore_claim(&a.sp.pos, &rq, &a, true, &ln, &adopted) == -EBUSY,
		      "a claim that never adopts took wire hops whose lane has frames pending");
	}
	CHECK(open_lane(&a, &a, &adopted) == 0 && adopted, "adoption");
	CHECK(send1(a.ln, 1) == -EAGAIN, "a frame was taken behind the previous owner's pending one");
	lcore_info(a.ln, &i);
	CHECK(i.tx_pending == 1 && i.state == RDMANY_TB_ST_QUIET, "pending %u state %u", i.tx_pending, i.state);
	/* the other end arrives: the old frame drains, the lane is usable */
	CHECK(open_lane(&b, &b, NULL) == 0, "open b");
	spin(&a, &b, 2);
	CHECK(lcore_tx_pending(a.ln) == 0, "not drained");
	CHECK(send1(b.ln, 0) == 0, "b speaks");
	spin(&a, &b, 2);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD, "a has not heard");
	kept = a.ln;
	lcore_release(a.ln);
	lcore_release(b.ln);
	spin(&a, &b, 3);
	/* after both owners: a keeps its drained lane, parked, as its only lane; b keeps nothing */
	CHECK(list_empty(&b.sp.pos.lanes), "b's drained lane outlived its owner");
	CHECK(a.sp.pos.lanes.next == &kept->node && kept->node.next == &a.sp.pos.lanes &&
	      !kept->owner && kept->state == RDMANY_TB_ST_PARKED && !lcore_tx_pending(kept),
	      "a's drained lane is not kept alone, parked");
	no_harm(&a, &b, 0);
	fini(&a, &b);
	CHECK(list_empty(&a.sp.pos.lanes) && list_empty(&b.sp.pos.lanes),
	      "lanes left after the end");
}

/* The model itself: what the old way (tear down at close, frames pending or not) does to the
 * controller with the hazard. If this did not trip, the other scenarios would prove nothing. */
static void t_model_trips(void)
{
	struct end a, b;

	pair(&a, &b, true, false);
	a.sp.pos.send_first = true;
	CHECK(open_lane(&a, &a, NULL) == 0, "open");
	CHECK(send1(a.ln, 0) == 0, "probe");
	spin(&a, &b, 2);
	lcore_release(a.ln);
	spin(&a, &b, 2);
	CHECK(!a.sp.stuck, "stuck before the forced teardown");
	CHECK(lcore_teardown_parked(&a.sp.pos, RDMANY_TB_DEFAULT_HOP, RDMANY_TB_DEFAULT_HOP) == 0, "forced teardown");
	CHECK(a.sp.stuck && a.sp.paths_off_over_pending == 1, "the model did not trip: stuck %d, %lu",
	      a.sp.stuck, a.sp.paths_off_over_pending);
	fini(&a, &b);
}

/* The peer's process dies in mid-stream: its kernel sinks, the survivor's ring empties. */
static void t_peer_killed(bool unlocked)
{
	struct end a, b;
	u32 sent = 0, slot = 0, n;
	int ret;

	pair(&a, &b, true, true);
	a.sp.pos.send_first = true;
	CHECK(open_lane(&a, &a, NULL) == 0 && open_lane(&b, &b, NULL) == 0, "open");
	CHECK(send1(a.ln, 0) == 0, "probe");
	spin(&a, &b, 2);
	CHECK(send1(b.ln, 0) == 0, "answer");
	spin(&a, &b, 2);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD && state(b.ln) == RDMANY_TB_ST_HEARD, "not heard");
	if (unlocked)
		CHECK(lcore_unlock(b.ln, RDMANY_TB_UNLOCKED_DESC) == 0, "unlock b");
	for (n = 0; n < 40; n++)
		CHECK(send1(a.ln, 1 + n) == 0, "stream %u", n);
	spin(&a, &b, 1);
	lcore_release(b.ln);			/* b's process is gone; b never gave a descriptor back */
	b.ln = NULL;
	for (n = 0; n < 2000; n++) {
		ret = send1(a.ln, slot++ % 64);
		if (!ret)
			sent++;
		else
			CHECK(ret == -EAGAIN, "send: %d", ret);
		if (ret || n % 16 == 15)
			spin(&a, &b, 1);
	}
	spin(&a, &b, 4);
	CHECK(sent > 1500, "the survivor could send only %u of 2000", sent);
	CHECK(lcore_tx_pending(a.ln) == 0, "the survivor's ring did not empty: %u", lcore_tx_pending(a.ln));
	lcore_release(a.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* The other host goes away under a link with frames queued. */
static void t_peer_host_gone(void)
{
	struct end a, b;

	pair(&a, &b, true, false);
	a.sp.pos.send_first = true;
	CHECK(open_lane(&a, &a, NULL) == 0, "open");
	CHECK(send1(a.ln, 0) == 0, "probe");
	spin(&a, &b, 2);
	a.sp.cabled = false;
	lcore_pos_peer(&a.sp.pos, false);
	CHECK(zaps == 1, "the register pages were not taken back: %u", zaps);
	CHECK(a.ln->status->link_alive == 0, "link_alive");
	CHECK(send1(a.ln, 1) == -ESHUTDOWN, "a frame was taken toward a host that is gone");
	lcore_release(a.ln);
	spin(&a, &b, 3);
	CHECK(!list_empty(&a.sp.pos.lanes), "torn down over a pending frame");
	no_harm(&a, &b, 0);
	{
		struct rdmany_tb_claim rq = { .ring_size = 64 };
		struct lcore_lane *ln;
		bool ad;

		/* the system says the host is back, but the two ends are still not joined: the back end
		 * cannot tie the lane to it, and the lane stays lost */
		lcore_pos_peer(&a.sp.pos, true);
		CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &ln, &ad) == -EBUSY, "a lost lane was adopted");
	}
	/* root's word: the model then shows what the rule protects from */
	CHECK(lcore_teardown_parked(&a.sp.pos, RDMANY_TB_DEFAULT_HOP, RDMANY_TB_DEFAULT_HOP) == 0, "forced teardown");
	CHECK(list_empty(&a.sp.pos.lanes), "lane left");
	CHECK(a.sp.stops_over_pending == 1, "the forced teardown was not seen by the model");
	fini(&a, &b);
	/* without frames pending a lost lane simply goes */
	pair(&a, &b, true, false);
	CHECK(open_lane(&a, &a, NULL) == 0, "open");
	lcore_pos_peer(&a.sp.pos, false);
	lcore_release(a.ln);
	spin(&a, &b, 2);
	CHECK(list_empty(&a.sp.pos.lanes), "a lost, drained lane stayed");
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* ---- a peer that goes with frames pending, and comes back or not ---------------------------------- */

static struct lcore_lane *lane_of(struct end *e)
{
	return list_empty(&e->sp.pos.lanes) ? NULL : list_entry(e->sp.pos.lanes.next, struct lcore_lane, node);
}

/* Both ends open a lane and hear each other. b speaks first: a may not, on an AMD-like end. */
static void hello2(struct end *a, struct end *b)
{
	CHECK(open_lane(a, a, NULL) == 0 && open_lane(b, b, NULL) == 0, "open");
	CHECK(send1(b->ln, 0) == 0, "b's probe");
	spin(a, b, 2);
	CHECK(state(a->ln) == RDMANY_TB_ST_HEARD && send1(a->ln, 0) == 0, "a's answer");
	spin(a, b, 2);
	CHECK(state(b->ln) == RDMANY_TB_ST_HEARD, "b has not heard");
}

/* a posts n frames that the pump has not moved yet, the cable is pulled under them, and both owners
 * leave: a's lane is parked lost with n pending, b's (nothing pending) goes. */
static struct lcore_lane *lost_with(struct end *a, struct end *b, u32 n)
{
	struct lcore_lane *ln;
	u32 i;

	for (i = 0; i < n; i++)
		CHECK(send1(a->ln, 1 + i) == 0, "frame %u", i);
	soft_cable_set(&a->sp, false);
	CHECK(!soft_cable_plugged(&a->sp) && !soft_cable_plugged(&b->sp), "the cable does not read as pulled");
	CHECK(a->ln->lost && b->ln->lost && !a->ln->status->link_alive && !b->ln->status->link_alive,
	      "the ends were not told that their peer went");
	CHECK(lcore_tx_pending(a->ln) == n, "pending %u, expected %u", lcore_tx_pending(a->ln), n);
	lcore_release(a->ln);
	lcore_release(b->ln);
	a->ln = b->ln = NULL;
	CHECK(list_empty(&b->sp.pos.lanes), "a lost lane with nothing pending stayed");
	ln = lane_of(a);
	CHECK(ln && ln->lost && ln->state == RDMANY_TB_ST_PARKED && lcore_tx_pending(ln) == n,
	      "the lane is not parked lost with its frames: %p", (void *)ln);
	return ln;
}

/* The adopted lane of a, its peer b with a fresh lane: a is QUIET until b's frame, then speaks. */
static void adopter_quiet(struct end *a, struct end *b)
{
	CHECK(state(a->ln) == RDMANY_TB_ST_QUIET, "the adopter is not quiet: %u", state(a->ln));
	CHECK(send1(a->ln, 0) == -ENOTCONN, "an end that may not send first spoke before a frame came in");
	CHECK(send1(b->ln, 0) == 0, "b speaks");
	spin(a, b, 2);
	CHECK(state(a->ln) == RDMANY_TB_ST_HEARD, "the adopter has not heard: %u", state(a->ln));
	CHECK(send1(a->ln, 0) == 0, "the adopter's answer");
	spin(a, b, 2);
}

/* The peer goes with frames pending, the owner leaves, the peer comes back: the janitor keeps coming
 * back to the lane, ties it to the peer again, the frames leave, and the next claim adopts it. */
static void t_lost_back(void)
{
	struct end a, b;
	struct lcore_lane *ln;
	unsigned long delivered;
	bool adopted;
	u32 i;

	pair(&a, &b, true, false);
	model_now = 1000;
	hello2(&a, &b);
	ln = lost_with(&a, &b, 5);
	/* the connection manager took the paths over the pending frames: the controller is suspect */
	CHECK(a.sp.ctl.suspect && !b.sp.ctl.suspect, "suspect: %d and %d", a.sp.ctl.suspect, b.sp.ctl.suspect);
	for (i = 0; ln && i < 5; i++) {
		model_now += 1000;
		soft_pump(&a.sp);
		CHECK(lcore_pos_janitor(&a.sp.pos) == LCORE_JANITOR_SLOW_MS,
		      "the janitor does not come back to a lane whose peer went (pass %u)", i);
	}
	soft_cable_set(&a.sp, true);
	CHECK(soft_cable_plugged(&a.sp) && soft_cable_plugged(&b.sp), "the cable does not read as plugged");
	lcore_pos_janitor(&a.sp.pos);
	CHECK(ln && !ln->lost && ln->paths_on && ln->state == RDMANY_TB_ST_PARKED,
	      "the lane did not get its paths back when its peer came back");
	delivered = a.sp.delivered;
	CHECK(open_lane(&b, &b, NULL) == 0, "b opens again");
	spin(&a, &b, 3);
	CHECK(lane_of(&a) == ln && lcore_tx_pending(ln) == 0 && a.sp.delivered == delivered + 5,
	      "the frames did not leave: pending %u, delivered %lu", ln ? lcore_tx_pending(ln) : 0,
	      a.sp.delivered - delivered);
	CHECK(!a.sp.ctl.suspect && !a.sp.ctl.stuck, "the controller sent and is still suspect (%d) or stuck (%d)",
	      a.sp.ctl.suspect, a.sp.ctl.stuck);
	CHECK(open_lane(&a, &a, &adopted) == 0 && adopted && a.ln == ln, "the lane was not adopted");
	if (a.ln) {
		adopter_quiet(&a, &b);
		lcore_release(a.ln);
	}
	if (b.ln)
		lcore_release(b.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* A claim that comes right after the peer's return, before the janitor's next pass. */
static void t_lost_claim_first(void)
{
	struct end a, b;
	bool adopted;

	pair(&a, &b, true, false);
	model_now = 1000;
	hello2(&a, &b);
	lost_with(&a, &b, 3);
	soft_cable_set(&a.sp, true);
	CHECK(open_lane(&a, &a, &adopted) == 0 && adopted, "a claim right after the peer's return was refused");
	if (a.ln) {
		CHECK(!a.ln->lost && lcore_tx_pending(a.ln) == 3, "lost %d, pending %u", a.ln->lost, lcore_tx_pending(a.ln));
		CHECK(open_lane(&b, &b, NULL) == 0, "b opens again");
		spin(&a, &b, 2);
		CHECK(lcore_tx_pending(a.ln) == 0, "the previous owner's frames did not leave");
		adopter_quiet(&a, &b);
		lcore_release(a.ln);
	}
	if (b.ln)
		lcore_release(b.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* peer_back fails once: the lane stays lost, a claim is refused, the janitor tries again and succeeds. */
static void t_lost_back_fails(void)
{
	struct end a, b;
	struct lcore_lane *ln, *got;
	bool adopted;
	int warns;

	pair(&a, &b, true, false);
	model_now = 1000;
	hello2(&a, &b);
	ln = lost_with(&a, &b, 2);
	a.sp.peer_back_fail = 1;
	soft_cable_set(&a.sp, true);
	warns = kshim_warns;
	model_now += 1000;
	CHECK(lcore_pos_janitor(&a.sp.pos) == LCORE_JANITOR_SLOW_MS, "the janitor will not try again");
	CHECK(ln && ln->lost && a.sp.peer_back_fail == 0, "peer_back was not tried, or the lane is not lost");
	CHECK(kshim_warns == warns + 1, "the failure was said %d times", kshim_warns - warns);
	{
		/* a claim tries too, and fails the same way: refused with the reason said once, and the
		 * failure itself not said again */
		struct rdmany_tb_claim rq = { .ring_size = 64 };

		a.sp.peer_back_fail = 1;
		CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &got, &adopted) == -EBUSY && !got,
		      "a lane still lost was given");
		CHECK(a.sp.peer_back_fail == 0 && kshim_warns == warns + 2,
		      "the claim did not try, or the log said %d things", kshim_warns - warns);
	}
	model_now += 1000;
	lcore_pos_janitor(&a.sp.pos);
	CHECK(ln && !ln->lost && a.sp.peer_backs == 1, "the janitor's next try did not tie the lane");
	CHECK(open_lane(&b, &b, NULL) == 0, "b opens again");
	spin(&a, &b, 2);
	CHECK(open_lane(&a, &a, &adopted) == 0 && adopted, "not adopted after the second try");
	if (a.ln) {
		CHECK(lcore_tx_pending(a.ln) == 0, "pending %u", lcore_tx_pending(a.ln));
		adopter_quiet(&a, &b);
		lcore_release(a.ln);
	}
	if (b.ln)
		lcore_release(b.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* The peer never comes back, on a controller that may be deactivated over pending frames: after the
 * delay the lane is torn down and its frames counted; a claim makes a fresh lane once the peer is there. */
static void t_lost_gone_drop(void)
{
	struct end a, b;
	struct lcore_lane *ln;
	bool adopted;

	pair(&a, &b, false, false);
	CHECK(a.sp.pos.drop_pending, "the software cable's default policy");
	model_now = 5000;
	hello2(&a, &b);
	ln = lost_with(&a, &b, 3);
	model_now += 10000;
	CHECK(lcore_pos_janitor(&a.sp.pos) == LCORE_JANITOR_SLOW_MS, "the janitor does not come back to the lane (10 s)");
	CHECK(lane_of(&a) == ln, "torn down after 10 s");
	model_now += lcore_lost_teardown_ms - 10000 - 1;
	CHECK(lcore_pos_janitor(&a.sp.pos) == LCORE_JANITOR_SLOW_MS, "the janitor does not come back to the lane (1 ms before the delay)");
	CHECK(lane_of(&a) == ln, "torn down before the delay");
	model_now += 1;
	CHECK(lcore_pos_janitor(&a.sp.pos) == 0, "the janitor still asks to be run");
	CHECK(list_empty(&a.sp.pos.lanes), "the lane outlived the delay");
	CHECK(a.sp.pos.lost_dropped == 3, "dropped %llu, expected 3", (unsigned long long)a.sp.pos.lost_dropped);
	CHECK(a.sp.stops_over_pending == 1 && a.sp.paths_off_over_pending == 0 && b.sp.stops_over_pending == 0,
	      "rings stopped over pending %lu, paths deactivated over pending %lu", a.sp.stops_over_pending,
	      a.sp.paths_off_over_pending);
	soft_cable_set(&a.sp, true);
	CHECK(open_lane(&a, &a, &adopted) == 0 && !adopted, "no fresh lane after the teardown");
	CHECK(open_lane(&b, &b, NULL) == 0, "b opens again");
	if (a.ln && b.ln) {
		CHECK(send1(a.ln, 0) == 0, "a's probe");
		spin(&a, &b, 2);
		CHECK(state(b.ln) == RDMANY_TB_ST_HEARD, "the fresh lane does not carry frames");
	}
	if (a.ln)
		lcore_release(a.ln);
	if (b.ln)
		lcore_release(b.ln);
	spin(&a, &b, 3);
	CHECK(list_empty(&a.sp.pos.lanes) && list_empty(&b.sp.pos.lanes), "lanes left");
	fini(&a, &b);
}

/* The peer never comes back, on a controller that may not be deactivated over pending frames: the lane
 * is still parked after ten times the delay, the janitor still asks to be run, the log said it once,
 * and root's teardown works. */
static void t_lost_gone_keep(void)
{
	struct end a, b;
	struct lcore_lane *ln;
	unsigned int i, next = 0;
	int warns;

	pair(&a, &b, true, false);
	CHECK(!a.sp.pos.drop_pending, "an AMD-like end that may drop pending frames");
	model_now = 5000;
	hello2(&a, &b);
	warns = kshim_warns;
	ln = lost_with(&a, &b, 3);
	CHECK(kshim_warns == warns + 1, "the lane's fate was said %d times", kshim_warns - warns);
	for (i = 0; i < 10 * lcore_lost_teardown_ms / 1000; i++) {
		model_now += 1000;
		soft_pump(&a.sp);
		next = lcore_pos_janitor(&a.sp.pos);
		if (next != LCORE_JANITOR_SLOW_MS)
			break;
	}
	CHECK(next == LCORE_JANITOR_SLOW_MS, "the janitor stopped coming back after %u s: %u", i, next);
	CHECK(lane_of(&a) == ln && ln->lost && ln->state == RDMANY_TB_ST_PARKED && lcore_tx_pending(ln) == 3,
	      "the lane is not parked lost with its frames after ten times the delay");
	CHECK(kshim_warns == warns + 1, "the lane's fate was said %d times", kshim_warns - warns);
	CHECK(a.sp.stops_over_pending == 0 && a.sp.paths_off_over_pending == 0, "deactivated over pending frames");
	CHECK(lcore_teardown_parked(&a.sp.pos, RDMANY_TB_DEFAULT_HOP, RDMANY_TB_DEFAULT_HOP) == 0, "root's teardown");
	CHECK(list_empty(&a.sp.pos.lanes), "the lane is left after root's teardown");
	/* root's word stops the rings over the pending frames: on this model of the faulty router that
	 * stops its transmit side, and the controller is suspect from then on */
	CHECK(a.sp.stops_over_pending == 1 && a.sp.paths_off_over_pending == 0 && a.sp.stuck && a.sp.ctl.suspect,
	      "root's teardown of a lost lane: rings stopped over pending %lu, paths deactivated %lu, stuck %d, suspect %d",
	      a.sp.stops_over_pending, a.sp.paths_off_over_pending, a.sp.stuck, a.sp.ctl.suspect);
	fini(&a, &b);
}

/* An owned lane whose peer goes stays lost for its owner, also once the peer is back; when the owner
 * leaves with frames pending, the lane follows the same rules as one left before the peer went. */
static void t_lost_owned(void)
{
	struct end a, b;
	struct lcore_lane *ln;
	bool adopted;
	u32 i;

	pair(&a, &b, true, false);
	model_now = 1000;
	hello2(&a, &b);
	for (i = 0; i < 4; i++)
		CHECK(send1(a.ln, 1 + i) == 0, "frame %u", i);
	soft_cable_set(&a.sp, false);
	ln = a.ln;
	CHECK(ln->status->link_alive == 0 && ln->lost, "the owner was not told");
	CHECK(send1(ln, 9) == -ESHUTDOWN && lcore_unlock(ln, RDMANY_TB_UNLOCKED_DESC) == -ESHUTDOWN,
	      "a lost lane took a frame or was unlocked");
	lcore_release(b.ln);
	b.ln = NULL;
	soft_cable_set(&a.sp, true);		/* the peer is back; a's owner has not looked */
	model_now += 1000;
	spin(&a, &b, 3);
	CHECK(ln->lost && ln->status->link_alive == 0 && ln->owner == &a && send1(ln, 9) == -ESHUTDOWN,
	      "an owned lost lane came back to life under its owner");
	CHECK(lcore_tx_pending(ln) == 4, "pending %u", lcore_tx_pending(ln));
	lcore_release(ln);			/* the owner saw link_alive 0 and leaves, frames pending */
	a.ln = NULL;
	CHECK(lane_of(&a) == ln && ln->state == RDMANY_TB_ST_PARKED, "not parked at its release");
	model_now += 1000;
	lcore_pos_janitor(&a.sp.pos);
	CHECK(!ln->lost && ln->paths_on, "the released lane did not get its paths back");
	CHECK(open_lane(&b, &b, NULL) == 0, "b opens again");
	spin(&a, &b, 2);
	CHECK(lcore_tx_pending(ln) == 0, "the frames did not leave");
	CHECK(open_lane(&a, &a, &adopted) == 0 && adopted && a.ln == ln, "not adopted");
	if (a.ln) {
		adopter_quiet(&a, &b);
		lcore_release(a.ln);
	}
	if (b.ln)
		lcore_release(b.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* Another host is cabled where the lane's peer was: the lane is not tied to it, none of its frames
 * reaches it, the claim of its hops is refused with the reason, and the delay runs as if the peer were
 * away: on a controller that may drop pending frames the lane is torn down; a fresh lane then talks to
 * the newcomer. */
static void t_lost_other_host_drop(void)
{
	struct end a, b;
	struct lcore_lane *ln, *got;
	unsigned long delivered;
	bool adopted;
	int warns;

	pair(&a, &b, false, false);
	model_now = 1000;
	hello2(&a, &b);
	ln = lost_with(&a, &b, 3);
	memset(a.sp.pos.remote_uuid, 0x77, 16);		/* another machine at this port */
	delivered = a.sp.delivered;
	warns = kshim_warns;
	soft_cable_set(&a.sp, true);
	model_now += 1000;
	CHECK(lcore_pos_janitor(&a.sp.pos) == LCORE_JANITOR_SLOW_MS, "the janitor does not come back");
	CHECK(ln->lost && a.sp.peer_backs == 0, "the lane was tied to another host");
	CHECK(kshim_warns == warns + 1, "the other host was said %d times", kshim_warns - warns);
	model_now += 1000;
	lcore_pos_janitor(&a.sp.pos);
	CHECK(kshim_warns == warns + 1, "the other host was said again");
	{
		struct rdmany_tb_claim rq = { .ring_size = 64 };

		CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &got, &adopted) == -EBUSY && !got,
		      "a lane kept for another host was given to a claim");
		CHECK(kshim_warns == warns + 2, "the refusal was not said");
	}
	CHECK(open_lane(&b, &b, NULL) == 0 && send1(b.ln, 0) == 0, "the newcomer's end opens and speaks");
	spin(&a, &b, 3);
	CHECK(a.sp.delivered == delivered && lcore_tx_pending(ln) == 3,
	      "a frame of the lane reached the newcomer: %lu", a.sp.delivered - delivered);
	model_now = 1000 + lcore_lost_teardown_ms - 1;
	lcore_pos_janitor(&a.sp.pos);
	CHECK(lane_of(&a) == ln, "torn down before the delay");
	model_now += 1;
	lcore_pos_janitor(&a.sp.pos);
	CHECK(list_empty(&a.sp.pos.lanes) && a.sp.pos.lost_dropped == 3,
	      "not torn down after the delay with another host there: dropped %llu",
	      (unsigned long long)a.sp.pos.lost_dropped);
	CHECK(a.sp.delivered == delivered, "a frame of the lane reached the newcomer at the teardown");
	CHECK(open_lane(&a, &a, &adopted) == 0 && !adopted, "no fresh lane toward the newcomer");
	if (a.ln) {
		CHECK(a.ln->peer_uuid[0] == 0x77, "the fresh lane does not talk to the newcomer");
		CHECK(send1(a.ln, 0) == 0, "the fresh lane's probe");
		spin(&a, &b, 2);
		CHECK(a.sp.delivered == delivered + 1, "the fresh lane does not carry frames");
		lcore_release(a.ln);
	}
	if (b.ln)
		lcore_release(b.ln);
	spin(&a, &b, 3);
	fini(&a, &b);
}

/* The same, where the controller may not be deactivated over pending frames: the lane is kept, still
 * not tied to the newcomer after ten times the delay; the newcomer goes, the lane's own host comes back
 * after it, and the lane is tied to it, its frames delivered, and adopted. */
static void t_lost_other_host_keep(void)
{
	struct end a, b;
	struct lcore_lane *ln;
	unsigned long delivered;
	bool adopted;
	u8 own[16];
	u64 lost_at;
	unsigned int i, next = 0;
	int warns;

	pair(&a, &b, true, false);
	model_now = 1000;
	hello2(&a, &b);
	ln = lost_with(&a, &b, 3);
	lost_at = ln->lost_at;
	memcpy(own, a.sp.pos.remote_uuid, 16);
	memset(a.sp.pos.remote_uuid, 0x77, 16);
	delivered = a.sp.delivered;
	warns = kshim_warns;
	soft_cable_set(&a.sp, true);
	CHECK(open_lane(&b, &b, NULL) == 0, "the newcomer's end opens");
	for (i = 0; i < 10 * lcore_lost_teardown_ms / 1000; i++) {
		model_now += 1000;
		if (b.ln && i % 10 == 0)
			send1(b.ln, 0);
		soft_pump(&a.sp);
		next = lcore_pos_janitor(&a.sp.pos);
		lcore_pos_janitor(&b.sp.pos);
		if (next != LCORE_JANITOR_SLOW_MS)
			break;
	}
	CHECK(next == LCORE_JANITOR_SLOW_MS, "the janitor stopped coming back: %u", next);
	CHECK(lane_of(&a) == ln && ln->lost && lcore_tx_pending(ln) == 3 && a.sp.peer_backs == 0,
	      "the lane was tied to another host, or went");
	CHECK(a.sp.delivered == delivered, "a frame of the lane reached the newcomer: %lu", a.sp.delivered - delivered);
	CHECK(kshim_warns == warns + 1, "the other host was said %d times", kshim_warns - warns);
	/* the newcomer goes: the lane's own host was away all along, its clock does not start again */
	soft_cable_set(&a.sp, false);
	if (b.ln)
		lcore_release(b.ln);
	b.ln = NULL;
	CHECK(ln->lost_at == lost_at, "another host's departure restarted the lane's clock");
	memcpy(a.sp.pos.remote_uuid, own, 16);
	soft_cable_set(&a.sp, true);
	model_now += 1000;
	lcore_pos_janitor(&a.sp.pos);
	CHECK(!ln->lost && a.sp.peer_backs == 1, "the lane was not tied to its own host when it came back");
	CHECK(open_lane(&b, &b, NULL) == 0, "its own host opens again");
	spin(&a, &b, 2);
	CHECK(lcore_tx_pending(ln) == 0 && a.sp.delivered == delivered + 3, "its frames did not leave");
	CHECK(open_lane(&a, &a, &adopted) == 0 && adopted && a.ln == ln, "not adopted");
	if (a.ln) {
		adopter_quiet(&a, &b);
		lcore_release(a.ln);
	}
	if (b.ln)
		lcore_release(b.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* A back end that gives no identity: two unknown hosts are not the same one. */
static void t_lost_unknown_host(void)
{
	struct end a, b;
	struct lcore_lane *ln;

	pair(&a, &b, false, false);
	memset(a.sp.pos.remote_uuid, 0, 16);
	model_now = 1000;
	hello2(&a, &b);
	ln = lost_with(&a, &b, 2);
	soft_cable_set(&a.sp, true);
	model_now += 1000;
	lcore_pos_janitor(&a.sp.pos);
	CHECK(ln->lost && a.sp.peer_backs == 0, "a lane made toward an unknown host was tied to an unknown host");
	model_now = 1000 + lcore_lost_teardown_ms;
	lcore_pos_janitor(&a.sp.pos);
	CHECK(list_empty(&a.sp.pos.lanes) && a.sp.pos.lost_dropped == 2, "not torn down after the delay");
	fini(&a, &b);
}

/* The position does not revive lanes: the peer comes back, the lane is not tied to it, follows the
 * delay rule, and is torn down with the peer there. */
static void t_lost_no_revive(void)
{
	struct end a, b;
	struct lcore_lane *ln, *got;
	bool adopted;
	int warns;

	pair(&a, &b, false, false);
	a.sp.pos.revive = false;
	model_now = 1000;
	hello2(&a, &b);
	warns = kshim_warns;
	ln = lost_with(&a, &b, 2);
	CHECK(kshim_warns == warns + 1, "the parked lane's fate was said %d times", kshim_warns - warns);
	soft_cable_set(&a.sp, true);
	model_now += 1000;
	CHECK(lcore_pos_janitor(&a.sp.pos) == LCORE_JANITOR_SLOW_MS, "the janitor does not come back");
	CHECK(ln->lost && a.sp.peer_backs == 0, "a lane was revived where the policy forbids it");
	{
		struct rdmany_tb_claim rq = { .ring_size = 64 };

		CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &got, &adopted) == -EBUSY && !got, "a lost lane was given");
	}
	model_now = 1000 + lcore_lost_teardown_ms;
	lcore_pos_janitor(&a.sp.pos);
	CHECK(list_empty(&a.sp.pos.lanes) && a.sp.pos.lost_dropped == 2,
	      "not torn down after the delay with its peer there and no revival");
	CHECK(open_lane(&a, &a, &adopted) == 0 && !adopted, "no fresh lane");
	if (a.ln)
		lcore_release(a.ln);
	spin(&a, &b, 3);
	fini(&a, &b);
}

#define DRAINED_GONE "the peer went, nothing pending: torn down"

/*
 * A kept lane, parked with nothing pending, goes with its peer: one line, where it goes, once. Not
 * said for an owned lane that its owner leaves after its peer went, for a lane parked with frames
 * pending whose peer went (it stays), nor for a kept lane at the position's end.
 */
static void t_lost_drained_said(void)
{
	char want[128];
	struct lcore_lane *ln;
	struct end a, b;
	int infos;

	kshim_watch = DRAINED_GONE;
	kshim_watched = 0;
	/* kept, drained, then the peer goes: said once, at the janitor's pass that frees it */
	pair(&a, &b, true, false);
	model_now = 900000;
	hello2(&a, &b);
	ln = a.ln;
	lcore_release(a.ln);
	lcore_release(b.ln);
	a.ln = b.ln = NULL;
	spin(&a, &b, 2);
	CHECK(lane_of(&a) == ln && ln->state == RDMANY_TB_ST_PARKED && !lcore_tx_pending(ln),
	      "not kept drained");
	snprintf(want, sizeof(want), "rdmany_tb: soft0: lane %u (wire hops 10 out 10 in): " DRAINED_GONE "\n",
		 ln->id);
	infos = kshim_infos;
	soft_cable_set(&a.sp, false);
	CHECK(kshim_infos == infos, "said before the lane went: %s", kshim_last);
	lcore_pos_janitor(&a.sp.pos);
	CHECK(list_empty(&a.sp.pos.lanes), "the kept, drained lane stayed after its peer went");
	CHECK(kshim_infos == infos + 1 && kshim_watched == 1 && !strcmp(kshim_last, want),
	      "the line: %d lines, last: %s", kshim_infos - infos, kshim_last);
	spin(&a, &b, 3);
	soft_cable_set(&a.sp, true);
	spin(&a, &b, 3);
	fini(&a, &b);
	CHECK(kshim_infos == infos + 1 && kshim_watched == 1, "said again, or another line: %s",
	      kshim_last);
	no_harm(&a, &b, 0);

	/* owned when the peer goes, drained, its owner leaves: the lane goes without the line */
	pair(&a, &b, true, false);
	hello2(&a, &b);
	soft_cable_set(&a.sp, false);
	lcore_release(a.ln);
	lcore_release(b.ln);
	a.ln = b.ln = NULL;
	spin(&a, &b, 3);
	CHECK(list_empty(&a.sp.pos.lanes), "an owned lost lane, drained, stayed after its release");
	CHECK(kshim_watched == 1, "said for an owned lane: %s", kshim_last);
	fini(&a, &b);
	no_harm(&a, &b, 0);

	/* parked with frames pending when the peer goes: it stays, and the position's end takes it */
	pair(&a, &b, true, false);
	hello2(&a, &b);
	ln = lost_with(&a, &b, 2);
	spin(&a, &b, 3);
	CHECK(lane_of(&a) == ln && ln->lost, "the lost lane with frames went");
	fini(&a, &b);
	CHECK(kshim_watched == 1, "said for a lane with frames pending: %s", kshim_last);

	/* kept, drained, its peer still there at the position's end; and a position that keeps nothing */
	pair(&a, &b, true, false);
	hello2(&a, &b);
	lcore_release(a.ln);
	lcore_release(b.ln);
	a.ln = b.ln = NULL;
	spin(&a, &b, 2);
	CHECK(!list_empty(&a.sp.pos.lanes), "not kept");
	fini(&a, &b);
	pair(&a, &b, false, false);
	hello2(&a, &b);
	lcore_release(a.ln);
	lcore_release(b.ln);
	a.ln = b.ln = NULL;
	spin(&a, &b, 2);
	CHECK(list_empty(&a.sp.pos.lanes), "a drained lane kept where nothing is kept");
	fini(&a, &b);
	CHECK(kshim_watched == 1, "said for a lane whose peer stayed: %s", kshim_last);
	no_harm(&a, &b, 0);
	kshim_watch = NULL;
}

/* ---- a controller whose transmit side has stopped --------------------------------------------- */

/* a (AMD-like) queues a frame toward b, which holds no lane (or, when b takes nothing, a lane whose
 * one receive descriptor a's previous frame filled); a's owner leaves and root tears the parked lane
 * down over it: the controller is suspect, and a faulty router has stopped sending. Then a opens a
 * lane again (and b one with all its receive descriptors, when it takes), b probes, a hears and
 * answers. */
static void fault_then_lanes(struct end *a, struct end *b, bool faulty, bool b_takes)
{
	a->sp.hazard = faulty;
	a->sp.pos.send_first = true;
	if (b_takes) {
		CHECK(open_lane(a, a, NULL) == 0 && send1(a->ln, 0) == 0, "a's frame toward nobody");
	} else {
		/* b's lane first, with the one receive descriptor a fresh lane posts before its
		 * paths (R4), which a's first frame fills: before the suspicion, so that the frame
		 * that leaves then is not seen by the watch */
		struct rdmany_tb_claim rq = { .ring_size = 64 };

		CHECK(lane_one_rx(&b->sp.pos, &rq, b, &b->ln) == 0, "b opens with one receive descriptor");
		CHECK(open_lane(a, a, NULL) == 0 && send1(a->ln, 1) == 0, "a's frame that fills it");
		spin(a, b, 2);
		CHECK(!lcore_tx_pending(a->ln) && send1(a->ln, 0) == 0,
		      "a's frame toward an end that takes nothing");
	}
	spin(a, b, 2);
	CHECK(lcore_tx_pending(a->ln) == 1, "the frame is not queued: %u", lcore_tx_pending(a->ln));
	lcore_release(a->ln);
	a->ln = NULL;
	CHECK(lcore_teardown_parked(&a->sp.pos, RDMANY_TB_DEFAULT_HOP, RDMANY_TB_DEFAULT_HOP) == 0, "root's teardown");
	CHECK(a->sp.ctl.suspect && a->sp.stuck == faulty, "after the teardown: suspect %d, stuck %d",
	      a->sp.ctl.suspect, a->sp.stuck);
	a->sp.pos.send_first = false;
	CHECK(open_lane(a, a, NULL) == 0, "a opens again");
	if (b_takes)
		CHECK(open_lane(b, b, NULL) == 0, "b opens");
	CHECK(send1(b->ln, 0) == 0, "b's probe");
	spin(a, b, 1);
	CHECK(state(a->ln) == RDMANY_TB_ST_HEARD && send1(a->ln, 0) == 0, "a's answer");
}

/* Steps of 250 ms for at most `ms`: b sends a frame at each step if it can (when `talk`), the pump and
 * both janitors run. Returns how long it ran: until a's controller was judged, or `ms`. */
static unsigned int watch_run(struct end *a, struct end *b, unsigned int ms, bool talk)
{
	unsigned int t;

	for (t = 0; t < ms && !a->sp.ctl.stuck; t += 250) {
		model_now += 250;
		if (talk && b->ln)
			send1(b->ln, 1 + t / 250 % 32);
		soft_pump(&a->sp);
		lcore_pos_janitor(&a->sp.pos);
		lcore_pos_janitor(&b->sp.pos);
	}
	return t;
}

/* The fault after a forced teardown over pending frames: suspect, the signature met, the verdict: port
 * DOWN, new claims refused, lanes left as they are, the recipe said once; a host interface that goes
 * and comes back starts with no verdict. */
static void t_stuck_verdict(void)
{
	struct rdmany_tb_claim rq = { .ring_size = 64, .hop_out = 11, .hop_in = 11 };
	struct end a, b;
	struct lcore_lane *got;
	unsigned long stops, offs;
	unsigned int t, downs;
	bool ad;
	int warns;

	pair(&a, &b, true, false);
	model_now = 1000;
	fault_then_lanes(&a, &b, true, true);
	CHECK(!a.sp.ctl.stuck && lcore_tx_pending(a.ln) == 1, "judged at once, or a's answer left a stuck router");
	warns = kshim_warns;
	downs = port_downs;
	stops = a.sp.stops_over_pending;
	offs = a.sp.paths_off_over_pending;
	t = watch_run(&a, &b, 4 * lcore_stuck_ms, true);
	CHECK(a.sp.ctl.stuck && lcore_pos_stuck(&a.sp.pos) && !a.sp.ctl.suspect, "no verdict after %u ms", t);
	CHECK(t >= lcore_stuck_ms && t <= lcore_stuck_ms + 1000, "the verdict came after %u ms", t);
	CHECK(port_downs == downs + 1, "port DOWN events: %u", port_downs - downs);
	CHECK(kshim_warns == warns + 1, "the recipe was said %d times", kshim_warns - warns);
	CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &got, &ad) == -ENETDOWN && !got,
	      "a claim on a stuck controller was not refused with ENETDOWN");
	CHECK(a.ln->state == RDMANY_TB_ST_HEARD && a.ln->rings_on && lcore_tx_pending(a.ln) == 1,
	      "the lane in place was touched");
	watch_run(&a, &b, 5 * lcore_stuck_ms, true);
	CHECK(kshim_warns == warns + 1 && port_downs == downs + 1, "the verdict was given again");
	CHECK(a.sp.stops_over_pending == stops && a.sp.paths_off_over_pending == offs,
	      "something was deactivated after the verdict");
	lcore_release(a.ln);
	lcore_release(b.ln);
	spin(&a, &b, 2);
	fini(&a, &b);
	/* the host interface went (fini) and comes back: no verdict on it any more */
	lcore_pos_attach(&a.sp.pos, &a.sp.ctl);
	CHECK(!lcore_pos_stuck(&a.sp.pos), "the verdict outlived the host interface's return");
	lcore_pos_detach(&a.sp.pos);
}

/* The same teardown on a router without the fault: the answer leaves, the suspicion ends, no verdict. */
static void t_stuck_healthy(void)
{
	struct end a, b;
	unsigned int downs;
	int warns;

	pair(&a, &b, true, false);
	model_now = 1000;
	fault_then_lanes(&a, &b, false, true);
	warns = kshim_warns;
	downs = port_downs;
	watch_run(&a, &b, 4 * lcore_stuck_ms, true);
	CHECK(!a.sp.ctl.suspect && !a.sp.ctl.stuck, "suspect %d, stuck %d after the controller sent",
	      a.sp.ctl.suspect, a.sp.ctl.stuck);
	CHECK(kshim_warns == warns && port_downs == downs, "a verdict on a healthy controller");
	lcore_release(a.ln);
	lcore_release(b.ln);
	spin(&a, &b, 2);
	fini(&a, &b);
}

/* A suspect controller (healthy) and a peer that takes no frame and then says nothing: a's answer stays
 * pending, but the peer's frames do not keep arriving: no verdict, the watch goes on. */
static void t_stuck_peer_silent(void)
{
	struct end a, b;
	unsigned int downs;

	pair(&a, &b, true, false);
	model_now = 1000;
	fault_then_lanes(&a, &b, false, false);
	downs = port_downs;
	watch_run(&a, &b, 10 * lcore_stuck_ms, false);
	CHECK(!a.sp.ctl.stuck && a.sp.ctl.suspect && lcore_tx_pending(a.ln) == 1,
	      "stuck %d, suspect %d, pending %u", a.sp.ctl.stuck, a.sp.ctl.suspect, lcore_tx_pending(a.ln));
	CHECK(port_downs == downs, "a port went DOWN");
	CHECK(lcore_pos_janitor(&a.sp.pos) == LCORE_JANITOR_WATCH_MS, "the watch stopped");
	lcore_release(a.ln);
	lcore_release(b.ln);
	spin(&a, &b, 2);
	fini(&a, &b);
}

/* A healthy controller with a backlog from before the suspicion: on hops 12 the peer keeps sending but
 * takes nothing (its one receive descriptor filled), so a's frames there wait; then another lane is torn
 * down over a pending frame. The backlog meets everything of the signature but posts made since the
 * suspicion: no verdict. */
static void t_stuck_backlog(void)
{
	struct rdmany_tb_claim r12 = { .ring_size = 64, .hop_out = 12, .hop_in = 12 };
	struct end a, b;
	struct lcore_lane *ya, *yb;
	unsigned int t;
	bool ad;
	u32 i;

	pair(&a, &b, true, false);
	a.sp.hazard = false;
	model_now = 1000;
	CHECK(lcore_claim(&a.sp.pos, &r12, &a, false, &ya, &ad) == 0 && lcore_start(ya) == 0 && post_rx_all(ya) == 0 &&
	      lcore_paths(ya) == 0, "a's lane on hops 12");
	CHECK(lane_one_rx(&b.sp.pos, &r12, &b, &yb) == 0, "b's lane on hops 12, with one receive descriptor");
	CHECK(send1(yb, 0) == 0, "b's probe on hops 12");
	soft_pump(&a.sp);
	CHECK(state(ya) == RDMANY_TB_ST_HEARD, "a has not heard on hops 12");
	CHECK(send1(ya, 10) == 0, "a's frame on hops 12 that fills b's receive descriptor");
	soft_pump(&a.sp);
	CHECK(!lcore_tx_pending(ya), "it did not leave: %u", lcore_tx_pending(ya));
	for (i = 0; i < 10; i++)
		CHECK(send1(ya, i) == 0, "a's frame %u on hops 12", i);
	soft_pump(&a.sp);
	CHECK(lcore_tx_pending(ya) == 10, "a's backlog: %u", lcore_tx_pending(ya));
	/* another lane, toward nobody, torn down over its frame: suspect */
	a.sp.pos.send_first = true;
	CHECK(open_lane(&a, &a, NULL) == 0 && send1(a.ln, 0) == 0, "a's frame toward nobody");
	spin(&a, &b, 1);
	lcore_release(a.ln);
	a.ln = NULL;
	CHECK(lcore_teardown_parked(&a.sp.pos, RDMANY_TB_DEFAULT_HOP, RDMANY_TB_DEFAULT_HOP) == 0 && a.sp.ctl.suspect,
	      "root's teardown, suspect");
	for (t = 0; t < 10 * lcore_stuck_ms && !a.sp.ctl.stuck; t += 250) {
		model_now += 250;
		send1(yb, 1 + t / 250 % 32);
		soft_pump(&a.sp);
		lcore_pos_janitor(&a.sp.pos);
		lcore_pos_janitor(&b.sp.pos);
	}
	CHECK(!a.sp.ctl.stuck && a.sp.ctl.suspect && lcore_tx_pending(ya) == 10,
	      "a verdict on a backlog from before the suspicion: stuck %d after %u ms", a.sp.ctl.stuck, t);
	lcore_release(ya);
	lcore_release(yb);
	spin(&a, &b, 2);
	fini(&a, &b);
}

/* Two positions of one controller: both go DOWN, and the second refuses claims too. */
static void t_stuck_two_positions(void)
{
	struct rdmany_tb_claim rq = { .ring_size = 64 };
	struct end a, b, c, d;
	struct lcore_lane *got;
	unsigned int downs, arms;
	bool ad;

	pair(&a, &b, true, false);
	pair(&c, &d, false, false);
	lcore_pos_detach(&c.sp.pos);
	lcore_pos_attach(&c.sp.pos, &a.sp.ctl);		/* another port of a's host interface */
	model_now = 1000;
	arms = janitor_arms;
	fault_then_lanes(&a, &b, true, true);
	CHECK(janitor_arms > arms, "the controller's positions were not armed");
	downs = port_downs;
	watch_run(&a, &b, 4 * lcore_stuck_ms, true);
	CHECK(lcore_pos_stuck(&a.sp.pos) && lcore_pos_stuck(&c.sp.pos), "stuck: %d and %d",
	      lcore_pos_stuck(&a.sp.pos), lcore_pos_stuck(&c.sp.pos));
	CHECK(port_downs == downs + 2, "port DOWN events: %u", port_downs - downs);
	CHECK(lcore_claim(&c.sp.pos, &rq, &c, false, &got, &ad) == -ENETDOWN && !got,
	      "a claim on the other position of a stuck controller was not refused");
	CHECK(!lcore_pos_stuck(&d.sp.pos) && !lcore_pos_stuck(&b.sp.pos), "a verdict on another controller");
	lcore_release(a.ln);
	lcore_release(b.ln);
	spin(&a, &b, 2);
	fini(&c, &d);
	fini(&a, &b);
}

/* ---- a transmit side that stops moving with nothing deactivated ---------------------------- */

/*
 * Steps of 250 ms for `ms`: b sends a frame every `talk` steps (0: never; when its lane takes one),
 * the pump and both janitors run. Returns the time at which `ln` was first seen stalled, or 0.
 */
static unsigned int stall_run(struct end *a, struct end *b, struct lcore_lane *ln, unsigned int ms,
			      unsigned int talk)
{
	unsigned int t, seen = 0;
	bool was = ln->stalled;

	for (t = 250; t <= ms; t += 250) {
		model_now += 250;
		if (talk && b->ln && (t / 250) % talk == 0)
			send1(b->ln, 1 + t / 250 % 32);
		soft_pump(&a->sp);
		lcore_pos_janitor(&a->sp.pos);
		lcore_pos_janitor(&b->sp.pos);
		if (!was && ln->stalled && !seen)
			seen = t;
	}
	return seen;
}

/*
 * The transmit side stops with nothing deactivated while the peer is heard: the verdict after
 * stall_ms and not before, one warning that prescribes no reset, nothing touched; the lane stays
 * stalled when its owner leaves and it is parked with its frames; the stall ends when the consumer
 * moves, with its line, its count and its length.
 */
static void t_stall_verdict(void)
{
	struct end a, b;
	struct lcore_lane *ln;
	unsigned int t, downs, arms;
	int warns, infos;
	u32 i;

	pair(&a, &b, false, false);
	CHECK(lcore_pos_set_keep_paths(&a.sp.pos, true) == 0, "keep_paths");
	model_now = 100000;
	arms = janitor_arms;
	hello2(&a, &b);
	CHECK(janitor_arms > arms, "the janitor was not armed when the lane's paths came up");
	ln = a.ln;
	spin(&a, &b, 1);
	CHECK(ln->stall_based && lcore_pos_janitor(&a.sp.pos) == LCORE_STALL_LOOK_MS,
	      "an owned lane is not looked at every %u ms", LCORE_STALL_LOOK_MS);
	a.sp.tx_hold = true;
	for (i = 0; i < 5; i++)
		CHECK(send1(ln, 1 + i) == 0, "frame %u", i);
	soft_pump(&a.sp);
	CHECK(lcore_tx_pending(ln) == 5, "pending %u", lcore_tx_pending(ln));
	warns = kshim_warns;
	downs = port_downs;
	t = stall_run(&a, &b, ln, lcore_stall_ms - 250, 1);
	CHECK(!t && !ln->stalled && kshim_warns == warns,
	      "judged stalled after %u ms, before stall_ms", t);
	CHECK(!ln->stall_waiting && lcore_pos_janitor(&a.sp.pos) == LCORE_STALL_CAND_MS,
	      "a candidate lane is not looked at every %u ms", LCORE_STALL_CAND_MS);
	t = stall_run(&a, &b, ln, 1500, 1);
	CHECK(ln->stalled && ln->stalls == 1, "not judged stalled");
	t += lcore_stall_ms - 250;
	CHECK(t >= lcore_stall_ms && t <= lcore_stall_ms + 1000,
	      "the verdict came %u ms after the frames were posted", t);
	CHECK(kshim_warns == warns + 1, "the verdict was said %d times", kshim_warns - warns);
	CHECK(strstr(kshim_last, "transmit stalled toward a live peer") &&
	      strstr(kshim_last, "5 transmit descriptors pending") &&
	      strstr(kshim_last, "peer is heard") &&
	      strstr(kshim_last, "kept its transmit ring with end-to-end flow control; it has cleared at "
			 "this end's next credit sync, within about 13 s; the lane is left as it is") &&
	      !strstr(kshim_last, "20 s") &&
	      strstr(kshim_last, "left as it is") && !strstr(kshim_last, "reset"),
	      "the verdict's line: %s", kshim_last);
	CHECK(!ln->stall_waiting, "a stalled lane is also shown waiting");
	CHECK(!a.sp.ctl.suspect && !a.sp.ctl.stuck && port_downs == downs,
	      "the controller was judged: suspect %d stuck %d", a.sp.ctl.suspect, a.sp.ctl.stuck);
	CHECK(ln->state == RDMANY_TB_ST_HEARD && ln->rings_on && ln->paths_on &&
	      lcore_tx_pending(ln) == 5, "the stalled lane was touched");
	/* time goes on: no second verdict; the owner leaves, the lane is parked, still stalled */
	stall_run(&a, &b, ln, 2000, 1);
	lcore_release(ln);
	a.ln = NULL;
	CHECK(lane_of(&a) == ln && ln->state == RDMANY_TB_ST_PARKED && lcore_tx_pending(ln) == 5,
	      "the stalled lane was not parked with its frames");
	stall_run(&a, &b, ln, 2000, 1);
	CHECK(ln->stalled && ln->stalls == 1 && kshim_warns == warns + 1,
	      "stalled %d, stalls %u, said %d times", ln->stalled, ln->stalls, kshim_warns - warns);
	/* the transmit side moves again: one line, the record */
	a.sp.tx_hold = false;
	infos = kshim_infos;
	model_now += LCORE_STALL_LOOK_MS;
	soft_pump(&a.sp);
	lcore_pos_janitor(&a.sp.pos);
	CHECK(!ln->stalled && ln->stalls == 1 && ln->stall_last_ms >= lcore_stall_ms + 4000 &&
	      lcore_tx_pending(ln) == 0, "stalled %d, stalls %u, last %llu ms", ln->stalled,
	      ln->stalls, ln->stall_last_ms);
	CHECK(kshim_infos > infos && strstr(kshim_last, "moves again") &&
	      strstr(kshim_last, "the stall lasted"), "the end's line: %s", kshim_last);
	CHECK(kshim_warns == warns + 1, "a warning at the stall's end");
	stall_run(&a, &b, ln, 1000, 0);
	CHECK(ln->stalls == 1 && !ln->stalled, "judged again");
	lcore_release(b.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/*
 * No verdict where the peer is not heard, only the state "waiting for a peer with no receiver":
 * the ordinary parked lane whose frames wait for an end that runs nothing, however long; and a
 * peer heard just before the candidate period began but silent in it. Once the peer is there and
 * speaks while the transmit side does not move, the parked lane is judged.
 */
static void t_stall_peer_silent(void)
{
	struct end a, b;
	struct lcore_lane *ln;
	unsigned int t;
	int warns;
	u32 i;

	pair(&a, &b, true, false);
	a.sp.pos.send_first = true;
	model_now = 200000;
	CHECK(open_lane(&a, &a, NULL) == 0 && send1(a.ln, 0) == 0, "a's frame toward nobody");
	spin(&a, &b, 2);
	ln = a.ln;
	lcore_release(a.ln);
	a.ln = NULL;
	CHECK(ln->state == RDMANY_TB_ST_PARKED && lcore_tx_pending(ln) == 1,
	      "not parked with its frame");
	warns = kshim_warns;
	t = stall_run(&a, &b, ln, 10 * lcore_stall_ms, 0);
	CHECK(!t && !ln->stalled && kshim_warns == warns,
	      "a parked lane whose peer runs nothing was judged after %u ms", t);
	CHECK(ln->stall_waiting, "a parked lane whose peer runs nothing is not shown waiting");
	CHECK(ln->stall_based && model_now - ln->stall_look_at < LCORE_STALL_LOOK_MS,
	      "a parked lane with a frame pending is not looked at");
	/* b comes and speaks while a's transmit side does not move: the parked lane is judged */
	a.sp.tx_hold = true;
	CHECK(open_lane(&b, &b, NULL) == 0, "b opens");
	t = stall_run(&a, &b, ln, 2 * lcore_stall_ms, 1);
	CHECK(t && ln->stalled && !ln->stall_waiting && kshim_warns == warns + 1,
	      "the parked lane was not judged once its peer spoke");
	a.sp.tx_hold = false;
	stall_run(&a, &b, ln, 1000, 0);
	CHECK(!ln->stalled && ln->stalls == 1 && lcore_tx_pending(ln) == 0, "the stall did not end");
	lcore_release(b.ln);
	b.ln = NULL;
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);

	/* heard just before the candidate period, silent in it */
	pair(&a, &b, false, false);
	model_now = 300000;
	hello2(&a, &b);
	ln = a.ln;
	spin(&a, &b, 1);
	CHECK(send1(b.ln, 1) == 0 && send1(b.ln, 2) == 0, "b's last frames");
	soft_pump(&a.sp);
	model_now += LCORE_STALL_LOOK_MS;
	lcore_pos_janitor(&a.sp.pos);		/* a look sees them arrive, nothing pending */
	a.sp.tx_hold = true;
	for (i = 0; i < 5; i++)
		CHECK(send1(ln, 1 + i) == 0, "frame %u", i);
	soft_pump(&a.sp);
	warns = kshim_warns;
	t = stall_run(&a, &b, ln, 10 * lcore_stall_ms, 0);
	CHECK(!t && !ln->stalled && ln->stall_waiting && kshim_warns == warns,
	      "judged after %u ms with the peer silent in the period, or not shown waiting", t);
	a.sp.tx_hold = false;
	lcore_release(a.ln);
	lcore_release(b.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/*
 * A consumer that moves at every look, however slowly (the peer gives one receive descriptor every
 * 500 ms), while the peer is heard: no verdict.
 */
static void t_stall_slow(void)
{
	struct rdmany_tb_claim rq = { .ring_size = 64 };
	struct rdmany_tb_post_entry e = { .word = 0 };
	struct end a, b;
	unsigned int t, step;
	int warns;
	u32 i, slot = 0;

	pair(&a, &b, false, false);
	model_now = 400000;
	CHECK(open_lane(&a, &a, NULL) == 0, "a opens");
	CHECK(lane_one_rx(&b.sp.pos, &rq, &b, &b.ln) == 0, "b opens with one receive descriptor");
	CHECK(send1(b.ln, 0) == 0, "b's probe");
	spin(&a, &b, 1);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD, "a has not heard");
	CHECK(send1(a.ln, 20) == 0, "a's frame that fills b's receive descriptor");
	spin(&a, &b, 1);
	CHECK(!lcore_tx_pending(a.ln), "it did not leave: %u", lcore_tx_pending(a.ln));
	for (i = 0; i < 20; i++)
		CHECK(send1(a.ln, i) == 0, "a's frame %u", i);
	spin(&a, &b, 1);
	CHECK(lcore_tx_pending(a.ln) == 20, "a's frames are not held: %u", lcore_tx_pending(a.ln));
	warns = kshim_warns;
	for (step = 1, t = 0; step <= 4 * lcore_stall_ms / 250; step++) {
		model_now += 250;
		if (step % 2 == 0) {
			/* one receive descriptor at b: one of a's frames leaves; a posts one more */
			e.slot = slot++ % b.ln->rx_slots;
			CHECK(lcore_post(b.ln, RDMANY_TB_RING_RX, 1, &e) == 0,
			      "b's receive descriptor %u", step);
			send1(a.ln, 20 + step % 32);
			send1(b.ln, 1 + step % 32);
		}
		soft_pump(&a.sp);
		lcore_pos_janitor(&a.sp.pos);
		lcore_pos_janitor(&b.sp.pos);
		if (a.ln->stalled && !t)
			t = step * 250;
	}
	CHECK(!t && kshim_warns == warns,
	      "a consumer moving at every look was judged stalled after %u ms", t);
	CHECK(lcore_tx_pending(a.ln) >= 15, "the backlog did not last: %u", lcore_tx_pending(a.ln));
	lcore_release(a.ln);
	lcore_release(b.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/*
 * stall_ms 0: never judged, and an owned lane alone keeps no janitor running; set to 0 while a
 * lane is stalled, the stall ends with its line.
 */
static void t_stall_off(void)
{
	struct end a, b;
	struct lcore_lane *ln;
	unsigned int t;
	int warns;
	u32 i;

	pair(&a, &b, false, false);
	model_now = 500000;
	lcore_stall_ms = 0;
	hello2(&a, &b);
	ln = a.ln;
	CHECK(lcore_pos_janitor(&a.sp.pos) == 0, "the janitor runs for an owned lane with stall_ms 0");
	a.sp.tx_hold = true;
	for (i = 0; i < 5; i++)
		CHECK(send1(ln, 1 + i) == 0, "frame %u", i);
	warns = kshim_warns;
	/* b speaks every 500 ms: a's 62 receive descriptors left must last both phases */
	t = stall_run(&a, &b, ln, 10000, 2);
	CHECK(!t && !ln->stalled && kshim_warns == warns && !ln->stall_based,
	      "judged with stall_ms 0 after %u ms", t);
	/* judged with the default, then 0 */
	lcore_stall_ms = 2000;
	spin(&a, &b, 1);
	t = stall_run(&a, &b, ln, 2 * lcore_stall_ms, 1);
	CHECK(t && ln->stalled, "not judged once stall_ms is 2000 again");
	lcore_stall_ms = 0;
	model_now += LCORE_STALL_LOOK_MS;
	lcore_pos_janitor(&a.sp.pos);
	CHECK(!ln->stalled && strstr(kshim_last, "stall_ms is 0") &&
	      strstr(kshim_last, "no longer judged"), "the stall did not end with stall_ms 0: %s",
	      kshim_last);
	CHECK(lcore_pos_janitor(&a.sp.pos) == 0, "the janitor still runs for the owned lane");
	lcore_stall_ms = 2000;
	a.sp.tx_hold = false;
	lcore_release(a.ln);
	lcore_release(b.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* A kept lane, parked and drained, costs no look: the janitor goes back to the sink's pace. */
static void t_stall_kept_drained(void)
{
	struct end a, b;
	struct lcore_lane *ln;
	unsigned int i, next = 0;

	pair(&a, &b, true, false);
	model_now = 600000;
	hello2(&a, &b);
	ln = a.ln;
	spin(&a, &b, 1);
	CHECK(lcore_pos_janitor(&a.sp.pos) == LCORE_STALL_LOOK_MS, "the owned lane is not looked at");
	lcore_release(a.ln);
	a.ln = NULL;
	CHECK(lane_of(&a) == ln && ln->state == RDMANY_TB_ST_PARKED && !lcore_tx_pending(ln),
	      "not kept drained");
	for (i = 0; i < 40; i++) {
		model_now += 100;
		next = lcore_pos_janitor(&a.sp.pos);
		CHECK(next != LCORE_STALL_LOOK_MS && !ln->stall_based,
		      "a parked, drained lane is looked at (pass %u)", i);
	}
	CHECK(next == LCORE_JANITOR_SLOW_MS, "the janitor's pace for the kept lane: %u", next);
	lcore_release(b.ln);
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/*
 * a, AMD-like, has heard b, whose lane takes nothing once a's answer has filled its one receive
 * descriptor: a's `n` frames wait for b's flow control; a's owner leaves and the lane is parked
 * with them.
 */
static struct lcore_lane *parked_held(struct end *a, struct end *b, u32 n)
{
	struct rdmany_tb_claim rq = { .ring_size = 64 };
	struct lcore_lane *ln;
	u32 i;

	CHECK(open_lane(a, a, NULL) == 0, "a opens");
	CHECK(lane_one_rx(&b->sp.pos, &rq, b, &b->ln) == 0, "b opens with one receive descriptor");
	CHECK(send1(b->ln, 0) == 0, "b's probe");
	spin(a, b, 1);
	CHECK(state(a->ln) == RDMANY_TB_ST_HEARD && send1(a->ln, 0) == 0,
	      "a's answer, which fills b's receive descriptor");
	spin(a, b, 1);
	CHECK(!lcore_tx_pending(a->ln), "it did not leave: %u", lcore_tx_pending(a->ln));
	for (i = 0; i < n; i++)
		CHECK(send1(a->ln, 1 + i) == 0, "a's frame %u", i);
	spin(a, b, 1);
	ln = a->ln;
	lcore_release(a->ln);
	a->ln = NULL;
	CHECK(lane_of(a) == ln && ln->state == RDMANY_TB_ST_PARKED && lcore_tx_pending(ln) == n,
	      "the lane is not parked with its %u frames", n);
	return ln;
}

/*
 * A parked lane's pending frames leave: one line with how many had been pending, at the janitor's
 * next look, or at the next claim of its wire hops when that comes first, or when its peer, back,
 * takes them; never twice, and never while frames are still pending.
 */
static void t_parked_left(void)
{
	char want[128];
	struct end a, b;
	struct lcore_lane *ln;
	bool adopted;
	int infos;

	/* the janitor's look */
	pair(&a, &b, true, false);
	model_now = 700000;
	ln = parked_held(&a, &b, 5);
	infos = kshim_infos;
	spin(&a, &b, 3);
	CHECK(kshim_infos == infos && lcore_tx_pending(ln) == 5,
	      "a line while the frames are still pending");
	CHECK(post_rx_all(b.ln) == 0, "b gives its receive descriptors");
	soft_pump(&a.sp);
	CHECK(lcore_tx_pending(ln) == 0, "the frames did not leave");
	lcore_pos_janitor(&a.sp.pos);
	snprintf(want, sizeof(want),
		 "lane %u (wire hops 10 out 10 in): the 5 transmit descriptors pending when it was parked have left",
		 ln->id);
	CHECK(kshim_infos == infos + 1 && strstr(kshim_last, want), "the line: %d lines, last: %s",
	      kshim_infos - infos, kshim_last);
	spin(&a, &b, 3);
	CHECK(kshim_infos == infos + 1, "said again");
	lcore_release(b.ln);
	spin(&a, &b, 2);
	no_harm(&a, &b, 0);
	fini(&a, &b);

	/* a claim of its hops comes first: the line at the claim, then the adoption */
	pair(&a, &b, true, false);
	ln = parked_held(&a, &b, 3);
	CHECK(post_rx_all(b.ln) == 0, "b gives its receive descriptors");
	soft_pump(&a.sp);
	infos = kshim_infos;
	CHECK(open_lane(&a, &a, &adopted) == 0 && adopted && a.ln == ln, "not adopted");
	snprintf(want, sizeof(want),
		 "lane %u (wire hops 10 out 10 in): the 3 transmit descriptors pending when it was parked have left",
		 ln->id);
	CHECK(kshim_infos == infos + 1 && strstr(kshim_last, want),
	      "the claim's line: %d lines, last: %s", kshim_infos - infos, kshim_last);
	spin(&a, &b, 3);
	CHECK(kshim_infos == infos + 1, "said again after the adoption");
	lcore_release(a.ln);
	lcore_release(b.ln);
	spin(&a, &b, 2);
	no_harm(&a, &b, 0);
	fini(&a, &b);

	/* the peer went with them pending, comes back, and takes them */
	pair(&a, &b, true, false);
	model_now = 800000;
	hello2(&a, &b);
	ln = lost_with(&a, &b, 4);
	soft_cable_set(&a.sp, true);
	lcore_pos_janitor(&a.sp.pos);
	CHECK(!ln->lost && lcore_tx_pending(ln) == 4, "the lane was not revived with its frames");
	infos = kshim_infos;
	CHECK(open_lane(&b, &b, NULL) == 0, "b opens again");
	soft_pump(&a.sp);
	lcore_pos_janitor(&a.sp.pos);
	/* the same pass also says that the controller, suspect since its peer went, sent */
	snprintf(want, sizeof(want),
		 "the 4 transmit descriptors pending when it was parked have left");
	CHECK(lcore_tx_pending(ln) == 0 && kshim_infos - infos <= 2 &&
	      said(want, kshim_infos - infos) == 1, "the revived lane's line: %d lines, last: %s",
	      kshim_infos - infos, kshim_last);
	infos = kshim_infos;
	spin(&a, &b, 3);
	CHECK(!said("have left", kshim_infos - infos), "said again after the revival");
	lcore_release(b.ln);
	spin(&a, &b, 2);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* ---- restart_tx: a kept transmit ring toward a new receive ring, end-to-end flow control ------ */

#define RESTARTED "adopted with its transmit ring enabled anew, paths kept (restart_tx)"

/* open_lane() with end-to-end flags `e2e` */
static int open_e2e(struct end *e, void *owner, u32 e2e, bool *adopted)
{
	struct rdmany_tb_claim rq = { .ring_size = 64, .e2e = e2e };
	bool ad;
	int ret = lcore_claim(&e->sp.pos, &rq, owner, false, &e->ln, &ad);

	if (adopted)
		*adopted = ad;
	if (ret)
		return ret;
	ret = lcore_start(e->ln);
	if (!ret && !ad)
		ret = post_rx_all(e->ln);
	if (!ret)
		ret = lcore_paths(e->ln);
	return ret;
}

/* every receive descriptor the lane can take again */
static void refill(struct lcore_lane *ln)
{
	static u32 slot;
	struct rdmany_tb_post_entry e = { .word = 0 };

	do
		e.slot = slot++ % ln->rx_slots;
	while (!lcore_post(ln, RDMANY_TB_RING_RX, 1, &e));
}

/* on fresh lanes of a and b: b probes, a answers with `n` frames in all, which b takes */
static void e2e_talk(struct end *a, struct end *b, u32 n)
{
	u32 i = 0, tries;

	CHECK(send1(b->ln, 0) == 0, "b's probe");
	spin(a, b, 2);
	CHECK(state(a->ln) == RDMANY_TB_ST_HEARD, "a has not heard");
	for (tries = 0; i < n && tries < 4 * n + 64; tries++) {
		int ret = send1(a->ln, i % 64);

		if (!ret && ++i % 32)
			continue;
		CHECK(!ret || ret == -EAGAIN, "a's frame %u: %d", i, ret);
		soft_pump(&a->sp);
		refill(b->ln);
	}
	for (tries = 0; tries < 4 && lcore_tx_pending(a->ln); tries++) {
		soft_pump(&a->sp);
		refill(b->ln);
	}
	CHECK(!lcore_tx_pending(a->ln) && a->ln->status->tx_posted == n,
	      "a's frames: %u pending, %llu posted, %u wanted", lcore_tx_pending(a->ln),
	      a->ln->status->tx_posted, n);
}

/*
 * a (AMD-like: keeps its lanes) and b (makes its lanes anew), the end-to-end flow control modelled
 * at both, lanes claimed with flags `e2e`: b probes, a answers with `n` frames in all, which b
 * takes; then a posts `held` more that never leave while b is there. Both owners leave: b's lane
 * goes, a's is kept, parked with its `held` frames (queued toward an end with no path), after
 * consuming n frames since its rings started. Returns a's lane.
 */
static struct lcore_lane *kept_after(struct end *a, struct end *b, u32 n, u32 held, u32 e2e)
{
	struct lcore_lane *ln;
	u32 i;

	pair(a, b, true, false);
	a->sp.e2e_model = b->sp.e2e_model = true;
	CHECK(open_e2e(a, a, e2e, NULL) == 0 && open_e2e(b, b, e2e, NULL) == 0, "open");
	e2e_talk(a, b, n);
	a->sp.tx_hold = true;
	for (i = 0; i < held; i++)
		CHECK(send1(a->ln, i) == 0, "a's held frame %u", i);
	ln = a->ln;
	lcore_release(b->ln);
	b->ln = NULL;
	spin(a, b, 2);
	a->sp.tx_hold = false;
	lcore_release(a->ln);
	a->ln = NULL;
	spin(a, b, 2);
	CHECK(lane_of(a) == ln && ln->state == RDMANY_TB_ST_PARKED && lcore_tx_pending(ln) == held &&
	      list_empty(&b->sp.pos.lanes), "a's lane is not kept with %u pending, or b's stayed", held);
	return ln;
}

/* b comes with a new lane, a claims its hops again: whether a adopted its kept lane */
static bool adopt_after(struct end *a, struct end *b, u32 e2e)
{
	bool adopted = false;

	CHECK(open_e2e(b, b, e2e, NULL) == 0, "b opens anew");
	CHECK(open_e2e(a, a, e2e, &adopted) == 0 && adopted, "a's kept lane was not adopted");
	return adopted;
}

/*
 * b probes, a hears it and answers: whether a's answer left within stall_ms and a second, b
 * speaking at every look meanwhile (else the stall's verdict has come)
 */
static bool answer_leaves(struct end *a, struct end *b)
{
	CHECK(send1(b->ln, 1) == 0, "b's probe");
	spin(a, b, 2);
	CHECK(state(a->ln) == RDMANY_TB_ST_HEARD, "a has not heard b's new lane");
	CHECK(send1(a->ln, 0) == 0, "a's answer");
	stall_run(a, b, a->ln, lcore_stall_ms + 1000, 1);
	return !lcore_tx_pending(a->ln);
}

/* the end of a scenario: the model lets what it holds go, both owners leave */
static void e2e_done(struct end *a, struct end *b)
{
	a->sp.e2e_model = b->sp.e2e_model = false;
	spin(a, b, 2);
	CHECK(!a->ln || !lcore_tx_pending(a->ln), "a's frames did not leave");
	if (a->ln)
		lcore_release(a->ln);
	if (b->ln)
		lcore_release(b->ln);
	a->ln = b->ln = NULL;
	spin(a, b, 3);
	no_harm(a, b, 0);
	fini(a, b);
}

/*
 * restart_tx off: a kept transmit ring that has consumed 100 frames (ring 64: the new peer ring's
 * first grant is 63, and (63 - 100) mod 8192 = 8155) stalls at the first exchange toward b's new
 * receive ring, as on the bench: the verdict comes, nothing is restarted.
 */
static void t_restart_off(void)
{
	struct end a, b;
	struct lcore_lane *ln;

	kshim_watch = RESTARTED;
	kshim_watched = 0;
	lcore_restart_tx = 0;			/* never, whatever the position says */
	model_now = 1000000;
	ln = kept_after(&a, &b, 100, 0, 3);
	if (adopt_after(&a, &b, 3)) {
		CHECK(!answer_leaves(&a, &b) && ln->stalled && lcore_tx_pending(ln) == 1,
		      "the kept ring did not stall toward the new receive ring: stalled %d, pending %u",
		      ln->stalled, lcore_tx_pending(ln));
		CHECK(a.sp.tx_restarts == 0 && !kshim_watched, "restarted with restart_tx off");
	}
	e2e_done(&a, &b);
	lcore_restart_tx = -1;
	kshim_watch = NULL;
}

/*
 * restart_tx on, the same lane: restarted inside the adoption, before the new owner can post, with
 * one line that gives the lane, N and why; the owner's indexes start from the restarted ring; the
 * exchange does not stall, and goes on.
 */
static void t_restart_on(void)
{
	char want[512];
	struct end a, b;
	struct lcore_lane *ln;
	struct rdmany_tb_lane_info i;
	unsigned long long posted;
	u32 k;

	kshim_watch = RESTARTED;
	kshim_watched = 0;
	lcore_restart_tx = 1;
	model_now = 1100000;
	ln = kept_after(&a, &b, 100, 0, 3);
	posted = ln->status->tx_posted;
	if (adopt_after(&a, &b, 3)) {
		snprintf(want, sizeof(want),
			 "rdmany_tb: soft0: lane %u (wire hops 10 out 10 in): " RESTARTED
			 ": it had consumed 100 frames since its last enable, and (63 - 100) mod 8192 = 8155, 4096 or more: the first exchange toward a peer with a new receive ring would stall; it counts from 0 again\n",
			 ln->id);
		CHECK(a.sp.tx_restarts == 1 && kshim_watched == 1 && !strcmp(kshim_last, want),
		      "restarts %lu, lines %u, last: %s", a.sp.tx_restarts, kshim_watched, kshim_last);
		lcore_info(a.ln, &i);
		CHECK(i.tx_head == 0 && i.tx_tail == 0 && i.tx_pending == 0 &&
		      a.sp.pos.ops->idx_read(a.ln, true) == 0 && ln->tx_base == posted &&
		      ln->status->tx_posted == posted && ln->paths_on && ln->rings_on &&
		      i.state == RDMANY_TB_ST_QUIET,
		      "after the restart: head %u tail %u pending %u word %#x base %llu posted %llu",
		      i.tx_head, i.tx_tail, i.tx_pending, a.sp.pos.ops->idx_read(a.ln, true),
		      ln->tx_base, ln->status->tx_posted);
		CHECK(answer_leaves(&a, &b) && !ln->stalled && !ln->stalls,
		      "the exchange stalled after the restart: pending %u", lcore_tx_pending(ln));
		for (k = 0; k < 40; k++)
			CHECK(send1(a.ln, 1 + k % 60) == 0, "a's frame %u after the restart", k);
		soft_pump(&a.sp);
		CHECK(!lcore_tx_pending(ln) && ln->ktx.head == 41 % 64,
		      "after the restart: pending %u, head %u", lcore_tx_pending(ln), ln->ktx.head);
	}
	e2e_done(&a, &b);
	CHECK(kshim_watched == 1, "said again: %u", kshim_watched);
	lcore_restart_tx = -1;
	kshim_watch = NULL;
}

/*
 * restart_tx on, no restart: N on the good side (30, and 4300: (63 - 4300) mod 8192 = 3955), where
 * the exchange does not stall; frames pending at the adoption, where it stalls as without the
 * parameter; a transmit ring without end-to-end flow control. (A ring a process wrote itself:
 * t_restart_uncounted.)
 */
static void t_restart_not(void)
{
	struct end a, b;
	struct lcore_lane *ln;

	kshim_watch = RESTARTED;
	kshim_watched = 0;
	lcore_restart_tx = 1;
	model_now = 1200000;

	ln = kept_after(&a, &b, 30, 0, 3);
	if (adopt_after(&a, &b, 3))
		CHECK(answer_leaves(&a, &b) && !ln->stalled && !a.sp.tx_restarts,
		      "N 30: restarts %lu, stalled %d", a.sp.tx_restarts, ln->stalled);
	e2e_done(&a, &b);

	ln = kept_after(&a, &b, 4300, 0, 3);
	if (adopt_after(&a, &b, 3))
		CHECK(answer_leaves(&a, &b) && !ln->stalled && !a.sp.tx_restarts,
		      "N 4300: restarts %lu, stalled %d", a.sp.tx_restarts, ln->stalled);
	e2e_done(&a, &b);

	/* 3 frames held when the owner left; N is 100, on the bad side: they stay, as the stall */
	ln = kept_after(&a, &b, 100, 3, 3);
	if (adopt_after(&a, &b, 3)) {
		CHECK(!a.sp.tx_restarts && lcore_tx_pending(ln) == 3 && !a.sp.stops_over_pending,
		      "frames pending: restarts %lu, pending %u", a.sp.tx_restarts, lcore_tx_pending(ln));
		CHECK(send1(b.ln, 1) == 0, "b's probe");
		stall_run(&a, &b, ln, lcore_stall_ms + 1000, 1);
		CHECK(ln->stalled && lcore_tx_pending(ln) == 3, "the held frames did not stall: %u",
		      lcore_tx_pending(ln));
	}
	e2e_done(&a, &b);

	/* no end-to-end flow control on the transmit ring */
	ln = kept_after(&a, &b, 100, 0, 2);
	if (adopt_after(&a, &b, 2))
		CHECK(answer_leaves(&a, &b) && !ln->stalled && !a.sp.tx_restarts,
		      "e2e 2: restarts %lu, stalled %d", a.sp.tx_restarts, ln->stalled);
	e2e_done(&a, &b);

	CHECK(!kshim_watched, "a restart was said: %s", kshim_last);
	lcore_restart_tx = -1;
	kshim_watch = NULL;
}

/*
 * restart_tx on, the back end cannot start the ring again: one warning, the lane torn down
 * (nothing was pending: nothing is deactivated over pending frames), the claim refused with the
 * back end's error; the next claim makes a fresh lane, which carries frames.
 */
static void t_restart_fails(void)
{
	struct end a, b;
	bool adopted = true;
	int warns, ret;

	lcore_restart_tx = 1;
	model_now = 1300000;
	kept_after(&a, &b, 100, 0, 3);
	CHECK(open_e2e(&b, &b, 3, NULL) == 0, "b opens anew");
	a.sp.tx_restart_fail = 1;
	warns = kshim_warns;
	ret = open_e2e(&a, &a, 3, &adopted);
	CHECK(ret == -EIO && !a.ln && list_empty(&a.sp.pos.lanes) && !a.sp.tx_restart_fail,
	      "a failed restart: %d, lanes left %d", ret, !list_empty(&a.sp.pos.lanes));
	CHECK(kshim_warns == warns + 1 && strstr(kshim_last, "could not be enabled anew at its adoption") &&
	      strstr(kshim_last, "nothing was pending: torn down, and the claim is refused"),
	      "the failure's line: %d lines, last: %s", kshim_warns - warns, kshim_last);
	CHECK(open_e2e(&a, &a, 3, &adopted) == 0 && !adopted, "no fresh lane after the failure");
	if (a.ln)
		CHECK(answer_leaves(&a, &b), "the fresh lane does not carry frames");
	e2e_done(&a, &b);
	lcore_restart_tx = -1;
}

/*
 * One adoption of a's kept lane (N 100 on a ring of 64: on the bad side) toward b's new receive ring,
 * with the module parameter at `force` and the position's own policy set to `own` while the lane is
 * kept: whether it is restarted (one line, no stall) or not (the stall, as without the parameter).
 */
static void restart_case(int force, bool own, bool want, const char *what)
{
	struct end a, b;
	struct lcore_lane *ln;

	kshim_watched = 0;
	lcore_restart_tx = force;
	ln = kept_after(&a, &b, 100, 0, 3);
	lcore_pos_set_restart_tx(&a.sp.pos, own);
	CHECK(a.sp.pos.restart_tx == own && lane_of(&a) == ln, "%s: the policy not set beside a kept lane",
	      what);
	if (adopt_after(&a, &b, 3)) {
		CHECK(a.sp.tx_restarts == (want ? 1u : 0u) && kshim_watched == (want ? 1u : 0u),
		      "%s: restarts %lu, lines %u", what, a.sp.tx_restarts, kshim_watched);
		CHECK(answer_leaves(&a, &b) == want && ln->stalled == !want, "%s: stalled %d, pending %u",
		      what, ln->stalled, lcore_tx_pending(ln));
	}
	e2e_done(&a, &b);
}

/*
 * restart_tx by policy. The module's default is auto: each position decides by its own policy, which
 * hw_tb.c sets by controller (on for AMD's routers, as pair() mirrors it; off on Intel's) and the
 * software cable leaves off; root changes it beside a kept lane, and it applies at the next adoption.
 * The parameter at 1 forces it on where the position says no, at 0 off where it says yes.
 */
static void t_restart_policy(void)
{
	struct end a, b;

	CHECK(lcore_restart_tx == -1, "the parameter's default is not auto: %d", lcore_restart_tx);
	pair(&a, &b, false, false);
	CHECK(!a.sp.pos.restart_tx && !b.sp.pos.restart_tx, "the software cable's default is on");
	fini(&a, &b);
	pair(&a, &b, true, false);
	CHECK(a.sp.pos.restart_tx && !b.sp.pos.restart_tx, "the AMD-like end's policy is off");
	fini(&a, &b);

	kshim_watch = RESTARTED;
	model_now = 1400000;
	restart_case(-1, true, true, "auto, AMD-like position");
	restart_case(-1, false, false, "auto, a position whose policy is off (Intel, the software cable)");
	restart_case(1, false, true, "forced on, a position whose policy is off");
	restart_case(0, true, false, "forced off, an AMD-like position");
	lcore_restart_tx = -1;
	kshim_watch = NULL;
}

/* ---- the peer's word on its receive ring (HEARD) and restart_tx -------------------------------- */

#define KEPT_AS_IS "adopted with its transmit ring as it is (restart_tx)"

/*
 * the owner's provider asks HEARD with the peer's word `peer`: struct rdmany_tb_heard, or (`old`) an
 * older provider's command, the header alone. The command is copied into memory of exactly its
 * length, as the RDMA core hands it over, so that a read past it is the sanitizer's to report.
 */
static int heard_says(struct lcore_lane *ln, u32 peer, bool old)
{
	struct rdmany_tb_heard h = { .hdr = { RDMANY_TB_CMD_HEARD, ln->id }, .peer = peer };
	u32 len = old ? sizeof(struct rdmany_tb_lane_cmd) : sizeof(h);
	void *cmd = malloc(len);
	int ret;

	memcpy(cmd, &h, len);
	ret = lcore_heard_peer(ln, cmd, len);
	free(cmd);
	return ret;
}

/*
 * What a lane keeps of the peer's word: the last one, from the new command (unknown bits ignored),
 * 0 from an older provider's; across its owner's release, its parking and its adoption; forgotten
 * when the peer's host goes, owned or parked, and not taken again on a lane whose peer went.
 */
static void t_peer_said(void)
{
	struct end a, b;
	struct lcore_lane *ln;
	bool adopted;

	pair(&a, &b, true, false);
	hello2(&a, &b);
	ln = a.ln;
	CHECK(!ln->peer_keeps_rx, "a new lane holds a word");
	CHECK(heard_says(ln, RDMANY_TB_PEER_KEEPS_RX, false) == 0 && ln->peer_keeps_rx &&
	      ln->state == RDMANY_TB_ST_HEARD, "the word was not kept, or the lane is not heard");
	CHECK(heard_says(ln, 0, false) == 0 && !ln->peer_keeps_rx, "a later 0 did not replace it");
	CHECK(heard_says(ln, 6, false) == 0 && !ln->peer_keeps_rx, "unknown bits read as the word");
	CHECK(heard_says(ln, 7, false) == 0 && ln->peer_keeps_rx, "the word beside unknown bits");
	CHECK(heard_says(ln, RDMANY_TB_PEER_KEEPS_RX, true) == 0 && !ln->peer_keeps_rx,
	      "an older provider's HEARD did not say 0");
	CHECK(heard_says(ln, RDMANY_TB_PEER_KEEPS_RX, false) == 0 && ln->peer_keeps_rx, "said again");
	/* a's owner leaves: the lane is kept with the word, and the next owner adopts it with it */
	lcore_release(a.ln);
	lcore_release(b.ln);
	a.ln = b.ln = NULL;
	spin(&a, &b, 2);
	CHECK(lane_of(&a) == ln && ln->state == RDMANY_TB_ST_PARKED && ln->peer_keeps_rx,
	      "the word did not stay with the kept lane");
	CHECK(open_lane(&b, &b, NULL) == 0 && open_lane(&a, &a, &adopted) == 0 && adopted &&
	      a.ln == ln && ln->peer_keeps_rx, "the word did not survive the adoption");
	CHECK(heard_says(b.ln, RDMANY_TB_PEER_KEEPS_RX, false) == 0 && b.ln->peer_keeps_rx, "b's word");
	/* the host goes: forgotten on an owned lane (b's) and on a parked one (a's, its owner gone) */
	lcore_release(a.ln);
	a.ln = NULL;
	CHECK(lane_of(&a) == ln && ln->peer_keeps_rx, "the word left with the owner");
	soft_cable_set(&a.sp, false);
	CHECK(ln->lost && !ln->peer_keeps_rx, "a parked lane kept the word of a host that went");
	CHECK(b.ln->lost && !b.ln->peer_keeps_rx, "an owned lane kept the word of a host that went");
	CHECK(heard_says(b.ln, RDMANY_TB_PEER_KEEPS_RX, false) == 0 && !b.ln->peer_keeps_rx,
	      "a word taken on a lane whose peer went");
	lcore_release(b.ln);
	b.ln = NULL;
	spin(&a, &b, 2);
	CHECK(list_empty(&a.sp.pos.lanes), "the drained, lost lane stayed");
	soft_cable_set(&a.sp, true);
	spin(&a, &b, 2);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/*
 * As kept_after() with nothing held, but b keeps its lanes too (a Mac library with its keep flag,
 * or a Linux host whose position keeps them), and a's owner was told b's word with HEARD: first
 * that b keeps its ring, then `says` (`old`: in an older provider's command). Both owners leave;
 * both lanes are kept.
 */
static struct lcore_lane *kept_both(struct end *a, struct end *b, u32 n, u32 says, bool old)
{
	struct lcore_lane *ln;

	pair(a, b, true, false);
	b->sp.pos.keep_paths = true;
	a->sp.e2e_model = b->sp.e2e_model = true;
	CHECK(open_e2e(a, a, 3, NULL) == 0 && open_e2e(b, b, 3, NULL) == 0, "open");
	e2e_talk(a, b, n);
	CHECK(heard_says(a->ln, RDMANY_TB_PEER_KEEPS_RX, false) == 0 && heard_says(a->ln, says, old) == 0,
	      "HEARD");
	ln = a->ln;
	lcore_release(b->ln);
	lcore_release(a->ln);
	a->ln = b->ln = NULL;
	spin(a, b, 2);
	CHECK(lane_of(a) == ln && ln->state == RDMANY_TB_ST_PARKED && lane_of(b) &&
	      lane_of(b)->state == RDMANY_TB_ST_PARKED, "both lanes are not kept");
	return ln;
}

/*
 * One adoption of a's kept lane (N 100, on the bad side) toward b's kept one, a's last word from b
 * being `says` (`old`: as an older provider passes it), the parameter at `force`: restarted or
 * adopted as it is, with the line of each, and the exchange goes on (the model's restarted ring
 * takes b's kept count at its first frame: it shows the decision, not what a real controller does
 * toward a kept ring, which the bench never held).
 */
static void keeps_case(int force, u32 says, bool old, bool want, const char *what)
{
	char kept[512];
	struct end a, b;
	struct lcore_lane *ln;

	kshim_watched = 0;
	lcore_restart_tx = force;
	ln = kept_both(&a, &b, 100, says, old);
	if (adopt_after(&a, &b, 3)) {
		snprintf(kept, sizeof(kept),
			 "rdmany_tb: soft0: lane %u (wire hops 10 out 10 in): " KEPT_AS_IS
			 ": it had consumed 100 frames since its last enable, and (63 - 100) mod 8192 = 8155, 4096 or more, would stall the first exchange toward a peer with a new receive ring, but the peer said it keeps its receive ring across its processes\n",
			 ln->id);
		CHECK(a.sp.tx_restarts == (want ? 1u : 0u) && kshim_watched == (want ? 1u : 0u) &&
		      (want ? strstr(kshim_last, RESTARTED) != NULL : !strcmp(kshim_last, kept)),
		      "%s: restarts %lu, lines %u, last: %s", what, a.sp.tx_restarts, kshim_watched,
		      kshim_last);
		CHECK(answer_leaves(&a, &b) && !ln->stalled, "%s: the exchange stalled", what);
	}
	e2e_done(&a, &b);
}

/* restart_tx and the peer's word: no restart toward a peer that said it keeps its receive ring */
static void t_peer_keeps(void)
{
	kshim_watch = RESTARTED;
	model_now = 1500000;
	keeps_case(-1, RDMANY_TB_PEER_KEEPS_RX, false, false, "the peer keeps its ring");
	keeps_case(1, RDMANY_TB_PEER_KEEPS_RX, false, false, "the peer keeps its ring, forced on");
	keeps_case(-1, 0, false, true, "the peer's later word: it makes its ring anew");
	keeps_case(-1, RDMANY_TB_PEER_KEEPS_RX, true, true, "an older provider's HEARD");
	lcore_restart_tx = -1;
	kshim_watch = NULL;
}

/*
 * The word goes with the peer's host: a's owner was told that b keeps its receive ring, then the
 * cable is pulled with 3 of a's frames pending, and a's lane is parked lost. The host comes back,
 * the lane is revived, and its frames leave toward the host's first lane after the link-up, which
 * is new. The next adoption of a's lane (N 103, on the bad side) restarts its transmit ring:
 * nothing said since the host came is a new ring.
 */
static void t_peer_keeps_cleared(void)
{
	struct end a, b;
	struct lcore_lane *ln;
	u32 i;

	kshim_watch = RESTARTED;
	kshim_watched = 0;
	model_now = 1600000;
	pair(&a, &b, true, false);
	a.sp.e2e_model = b.sp.e2e_model = true;
	CHECK(open_e2e(&a, &a, 3, NULL) == 0 && open_e2e(&b, &b, 3, NULL) == 0, "open");
	e2e_talk(&a, &b, 100);
	ln = a.ln;
	CHECK(heard_says(ln, RDMANY_TB_PEER_KEEPS_RX, false) == 0 && ln->peer_keeps_rx, "the word");
	a.sp.tx_hold = true;
	for (i = 0; i < 3; i++)
		CHECK(send1(ln, i) == 0, "a's held frame %u", i);
	soft_cable_set(&a.sp, false);
	CHECK(ln->lost && !ln->peer_keeps_rx && lcore_tx_pending(ln) == 3,
	      "the departure: lost %d, word %d, pending %u", ln->lost, ln->peer_keeps_rx,
	      lcore_tx_pending(ln));
	lcore_release(a.ln);
	lcore_release(b.ln);
	a.ln = b.ln = NULL;
	CHECK(lane_of(&a) == ln && ln->lost && ln->state == RDMANY_TB_ST_PARKED, "not parked lost");
	/* the model lets the frames go toward the new lane, as the bench's credit sync would */
	a.sp.tx_hold = false;
	a.sp.e2e_model = b.sp.e2e_model = false;
	soft_cable_set(&a.sp, true);
	lcore_pos_janitor(&a.sp.pos);
	CHECK(!ln->lost && ln->paths_on, "not revived");
	CHECK(open_e2e(&b, &b, 3, NULL) == 0, "the host's first lane after the link-up");
	spin(&a, &b, 3);
	CHECK(!lcore_tx_pending(ln) && ln->state == RDMANY_TB_ST_PARKED && !ln->peer_keeps_rx,
	      "after the revival: pending %u, word %d", lcore_tx_pending(ln), ln->peer_keeps_rx);
	lcore_release(b.ln);
	b.ln = NULL;
	spin(&a, &b, 2);
	a.sp.e2e_model = b.sp.e2e_model = true;
	if (adopt_after(&a, &b, 3)) {
		CHECK(a.sp.tx_restarts == 1 && kshim_watched == 1 &&
		      strstr(kshim_last, "it had consumed 103 frames since its last enable"),
		      "the first adoption after the link-up: restarts %lu, lines %u, last: %s",
		      a.sp.tx_restarts, kshim_watched, kshim_last);
		CHECK(answer_leaves(&a, &b) && !ln->stalled, "the exchange stalled after the link-up");
	}
	e2e_done(&a, &b);
	kshim_watch = NULL;
}

/* ---- restart_tx on a lane a process wrote (trust levels 1 and 2) --------------------------------- */

#define RESTARTED_UNCOUNTED RESTARTED ": a process wrote its transmit descriptors since its last enable"

/*
 * a and b as in kept_after() (`b_keeps`: as in kept_both(), a's owner told so), but once a has
 * answered with `n` frames of the kernel's, a's process takes the descriptors over (trust `level`,
 * 1 or 2) and sends `k` more itself, writing each descriptor and ringing the doorbell: a KICK at
 * level 1, its own store into the index word at level 2, which the kernel does not see. The
 * kernel's count stays at n while the ring consumed n + k. Both owners leave; a's lane is kept.
 */
static struct lcore_lane *kept_written(struct end *a, struct end *b, u32 n, u32 k, u32 level,
				     bool b_keeps)
{
	struct rdmany_tb_lane_info info;
	struct lcore_lane *ln;
	u32 i, head;

	pair(a, b, true, false);
	b->sp.pos.keep_paths = b_keeps;
	a->sp.e2e_model = b->sp.e2e_model = true;
	CHECK(open_e2e(a, a, 3, NULL) == 0 && open_e2e(b, b, 3, NULL) == 0, "open");
	e2e_talk(a, b, n);
	ln = a->ln;
	if (b_keeps)
		CHECK(heard_says(ln, RDMANY_TB_PEER_KEEPS_RX, false) == 0, "HEARD");
	CHECK(lcore_unlock(ln, RDMANY_TB_UNLOCKED_DESC) == 0 && ln->tx_uncounted &&
	      (level < 2 || lcore_unlock(ln, RDMANY_TB_UNLOCKED_REGS) == 0),
	      "a's process did not take the ring over at level %u", level);
	lcore_info(ln, &info);
	head = info.tx_head;
	for (i = 0; i < k; i++) {
		struct rdmany_tb_desc *d = &ln->ktx.d[head];

		d->addr = soft_hw_ops.slot_addr(ln, true, i % 64);
		d->time = 0;
		WRITE_ONCE(d->word, 64 | (1u << RDMANY_TB_D_SOF_SHIFT) | (2u << RDMANY_TB_D_EOF_SHIFT) |
				    RDMANY_TB_D_POSTED);
		head = (head + 1) % ln->ring_size;
		if (level < 2)
			CHECK(lcore_kick(ln, RDMANY_TB_RING_TX, head) == 0, "a's process's kick %u", i);
		else
			ln->pos->ops->idx_write(ln, true, head << 16);
		soft_pump(&a->sp);
		refill(b->ln);
	}
	CHECK(!lcore_tx_pending(ln) && ln->status->tx_posted == n,
	      "a's process's frames: %u pending, the kernel's count %llu", lcore_tx_pending(ln),
	      ln->status->tx_posted);
	lcore_release(b->ln);
	lcore_release(a->ln);
	a->ln = b->ln = NULL;
	spin(a, b, 2);
	CHECK(lane_of(a) == ln && ln->state == RDMANY_TB_ST_PARKED && !lcore_tx_pending(ln) &&
	      ln->tx_uncounted && !ln->unlock && (b_keeps ? lane_of(b) != NULL : !lane_of(b)),
	      "a's lane is not kept as written");
	return ln;
}

/*
 * The adoption of a kept lane a process wrote: N is not known (the kernel counted n of n + k), and
 * the ring is enabled anew whatever it was, toward a peer that did not say it keeps its ring.
 *   - level 1, 30 + 70 (N 100, on the bad side; the kernel's count, 30, is on the good side):
 *     restarted with its own line; the ring counts from 0, the kernel's count is the lane's again
 *     (tx_uncounted clear, tx_base at tx_posted); the exchange goes on;
 *   - the same with restart_tx forced off: the stall, which the kernel's count would not foretell;
 *   - level 2, 30 + 0 (N 30, on the good side): restarted all the same, since the kernel cannot
 *     tell, and harmless: the exchange goes on;
 *   - level 1, 30 + 70, toward a peer that keeps its ring and said so: adopted as it is, its line.
 */
static void t_restart_uncounted(void)
{
	char want[512];
	struct end a, b;
	struct lcore_lane *ln;

	kshim_watch = RESTARTED;
	model_now = 1700000;

	kshim_watched = 0;
	ln = kept_written(&a, &b, 30, 70, 1, false);
	if (adopt_after(&a, &b, 3)) {
		snprintf(want, sizeof(want),
			 "rdmany_tb: soft0: lane %u (wire hops 10 out 10 in): " RESTARTED_UNCOUNTED
			 ", so its count of frames is not known and the first exchange toward a peer with a new receive ring may stall; it counts from 0 again\n",
			 ln->id);
		CHECK(a.sp.tx_restarts == 1 && kshim_watched == 1 && !strcmp(kshim_last, want),
		      "level 1: restarts %lu, lines %u, last: %s", a.sp.tx_restarts, kshim_watched,
		      kshim_last);
		CHECK(!ln->tx_uncounted && ln->tx_base == ln->status->tx_posted && ln->ktx.head == 0 &&
		      ln->ktx.tail == 0 && a.sp.pos.ops->idx_read(ln, true) == 0,
		      "after the restart: uncounted %d, base %llu, posted %llu, head %u", ln->tx_uncounted,
		      ln->tx_base, ln->status->tx_posted, ln->ktx.head);
		CHECK(answer_leaves(&a, &b) && !ln->stalled, "level 1: the exchange stalled");
	}
	e2e_done(&a, &b);

	kshim_watched = 0;
	lcore_restart_tx = 0;
	ln = kept_written(&a, &b, 30, 70, 1, false);
	if (adopt_after(&a, &b, 3)) {
		CHECK(!a.sp.tx_restarts && !kshim_watched && ln->tx_uncounted, "restarted while off");
		CHECK(!answer_leaves(&a, &b) && ln->stalled,
		      "the written ring at N 100 did not stall without a restart");
	}
	e2e_done(&a, &b);
	lcore_restart_tx = -1;

	kshim_watched = 0;
	ln = kept_written(&a, &b, 30, 0, 2, false);
	if (adopt_after(&a, &b, 3)) {
		CHECK(a.sp.tx_restarts == 1 && kshim_watched == 1 &&
		      strstr(kshim_last, RESTARTED_UNCOUNTED) && !ln->tx_uncounted,
		      "level 2: restarts %lu, lines %u, last: %s", a.sp.tx_restarts, kshim_watched,
		      kshim_last);
		CHECK(answer_leaves(&a, &b) && !ln->stalled, "level 2: the exchange stalled");
	}
	e2e_done(&a, &b);

	kshim_watched = 0;
	ln = kept_written(&a, &b, 30, 70, 1, true);
	if (adopt_after(&a, &b, 3)) {
		snprintf(want, sizeof(want),
			 "rdmany_tb: soft0: lane %u (wire hops 10 out 10 in): " KEPT_AS_IS
			 ": a process wrote its transmit descriptors since its last enable, so its count of frames is not known, but the peer said it keeps its receive ring across its processes\n",
			 ln->id);
		CHECK(!a.sp.tx_restarts && !kshim_watched && !strcmp(kshim_last, want) &&
		      ln->tx_uncounted, "toward a keeping peer: restarts %lu, last: %s",
		      a.sp.tx_restarts, kshim_last);
		CHECK(answer_leaves(&a, &b) && !ln->stalled, "toward a keeping peer: the exchange stalled");
	}
	e2e_done(&a, &b);
	kshim_watch = NULL;
}

/* ---- keep_one: of one owner's lanes, the lowest kept toward a peer that makes them anew ---- */

#define KEEP_ONE_GONE "no owner, nothing pending: torn down (keep_one)"
#define KEEP_ONE_WHY ": its owner also held a lane on wire hop out 10, and toward a peer " \
	"that has not said it keeps its receive ring across its processes only an owner's " \
	"lane with the lowest wire hop out is kept"
#define KEEP_ONE_PARKED "transmit descriptors pending (keep_one)"

/* owners: a process at each end (a's next process: pa2), and two of one lane each at a */
static int pa, pa2, pb, pb2, p10, p11;

/*
 * a lane of e on wire hops `hop` both ways, claimed by `owner`, started, a fresh one's receive
 * descriptors posted, its paths enabled
 */
static int open_hop(struct end *e, void *owner, u32 hop, struct lcore_lane **out, bool *adopted)
{
	struct rdmany_tb_claim rq = { .ring_size = 64, .hop_out = hop, .hop_in = hop };
	bool ad;
	int ret = lcore_claim(&e->sp.pos, &rq, owner, false, out, &ad);

	if (adopted)
		*adopted = ad;
	if (ret)
		return ret;
	ret = lcore_start(*out);
	if (!ret && !ad)
		ret = post_rx_all(*out);
	if (!ret)
		ret = lcore_paths(*out);
	return ret;
}

/* on a's lane `la` and b's `lb`, on the same hops: b probes, a hears and answers, b hears */
static void talk(struct end *a, struct end *b, struct lcore_lane *la, struct lcore_lane *lb)
{
	CHECK(send1(lb, 0) == 0, "b's probe on hop %u", lb->hop_out);
	spin(a, b, 2);
	CHECK(state(la) == RDMANY_TB_ST_HEARD && send1(la, 0) == 0, "a's answer on hop %u",
	      la->hop_out);
	spin(a, b, 2);
	CHECK(state(lb) == RDMANY_TB_ST_HEARD, "b has not heard on hop %u", lb->hop_out);
}

/* the lanes of e's position, and whether `ln` is one of them */
static unsigned int lanes_at(struct end *e, struct lcore_lane *ln, bool *has)
{
	struct lcore_lane *m;
	unsigned int n = 0;

	*has = false;
	list_for_each_entry(m, &e->sp.pos.lanes, node) {
		n++;
		if (m == ln)
			*has = true;
	}
	return n;
}

/*
 * One process at each end with two lanes, wire hops 10 and 11 (a's owner pa, b's pb), each heard
 * both ways; a's owner was told b's word `says` with HEARD (bit 0 on hop 10, bit 1 on hop 11). Then
 * b's process ends (its lanes go, or are kept where b's position keeps them).
 */
static void two_lanes_up(struct end *a, struct end *b, u32 says, struct lcore_lane **a10,
			 struct lcore_lane **a11)
{
	struct lcore_lane *b10, *b11;

	CHECK(open_hop(a, &pa, 10, a10, NULL) == 0 && open_hop(a, &pa, 11, a11, NULL) == 0 &&
	      open_hop(b, &pb, 10, &b10, NULL) == 0 && open_hop(b, &pb, 11, &b11, NULL) == 0,
	      "the two lanes of each end");
	talk(a, b, *a10, b10);
	talk(a, b, *a11, b11);
	CHECK(heard_says(*a10, (says & 1) ? RDMANY_TB_PEER_KEEPS_RX : 0, false) == 0 &&
	      heard_says(*a11, (says & 2) ? RDMANY_TB_PEER_KEEPS_RX : 0, false) == 0, "HEARD");
	lcore_release(b10);
	lcore_release(b11);
}

/*
 * a's process, which held hops 10 and 11, ends: its lanes are released in the order of `first`
 * (10 or 11). Whether a's lane on hop 11 is still there.
 */
static bool two_lanes_end(struct end *a, struct lcore_lane *a10, struct lcore_lane *a11, u32 first)
{
	bool has;

	lcore_release(first == 10 ? a10 : a11);
	lcore_release(first == 10 ? a11 : a10);
	lanes_at(a, a11, &has);
	return has;
}

/*
 * An AMD-like end (keep_one on by its policy) toward a peer that makes its lanes anew and said
 * nothing: of a process's two lanes, drained, the one on hop 10 is kept and the one on hop 11 is
 * torn down with its line, whatever the order of the releases: at the process's end, 10 then 11
 * (10 is kept while 11 is still held) or 11 then 10 (11 goes at once while 10 is held). The paths
 * of the lane torn down go over nothing pending.
 */
static void t_keep_one(void)
{
	char want[512];
	struct lcore_lane *a10, *a11;
	struct end a, b;
	unsigned int first, n, id;
	bool has;

	kshim_watch = KEEP_ONE_GONE;
	for (first = 10; first <= 11; first++) {
		kshim_watched = 0;
		pair(&a, &b, true, false);
		two_lanes_up(&a, &b, 0, &a10, &a11);
		CHECK(list_empty(&b.sp.pos.lanes), "b's lanes stayed");
		id = a11->id;
		snprintf(want, sizeof(want),
			 "rdmany_tb: soft0: lane %u (wire hops 11 out 11 in): " KEEP_ONE_GONE
			 KEEP_ONE_WHY "\n", id);
		lcore_release(first == 10 ? a10 : a11);
		if (first == 10) {
			CHECK(lanes_at(&a, a10, &has) == 2 && has &&
			      a10->state == RDMANY_TB_ST_PARKED && !kshim_watched,
			      "10 first: not kept beside 11");
			lcore_release(a11);
		} else {
			CHECK(kshim_watched == 1 && !strcmp(kshim_last, want) &&
			      lanes_at(&a, a10, &has) == 1 && has && a10->owner == &pa,
			      "11 first: not torn down at once: %s", kshim_last);
			lcore_release(a10);
		}
		n = lanes_at(&a, a10, &has);
		CHECK(n == 1 && has && a10->state == RDMANY_TB_ST_PARKED && !lcore_tx_pending(a10),
		      "%u first: hop 10 not kept alone (%u lanes)", first, n);
		CHECK(kshim_watched == 1 && said(want, KSHIM_LINES) == 1,
		      "%u first: the line, %u times: %s", first, kshim_watched, kshim_last);
		spin(&a, &b, 3);
		CHECK(lanes_at(&a, a10, &has) == 1 && has, "the kept lane went");
		no_harm(&a, &b, 0);
		fini(&a, &b);
	}
	kshim_watch = NULL;
}

/*
 * The peer's word: toward a peer that said, on both lanes, that it keeps its receive ring, both
 * lanes are kept, as before; the word is each lane's own, so a lane whose peer said nothing goes
 * beside one whose peer said it keeps its ring.
 */
static void t_keep_one_peer_keeps(void)
{
	struct lcore_lane *a10, *a11;
	struct end a, b;
	bool has;

	kshim_watch = KEEP_ONE_GONE;
	kshim_watched = 0;
	pair(&a, &b, true, false);
	b.sp.pos.keep_paths = true;		/* a peer that keeps its lanes, and says so */
	two_lanes_up(&a, &b, 3, &a10, &a11);
	CHECK(two_lanes_end(&a, a10, a11, 10) && lanes_at(&a, a10, &has) == 2 && has &&
	      a11->state == RDMANY_TB_ST_PARKED && !kshim_watched,
	      "the word said on both: not both kept");
	spin(&a, &b, 3);
	no_harm(&a, &b, 0);
	fini(&a, &b);

	pair(&a, &b, true, false);
	two_lanes_up(&a, &b, 2, &a10, &a11);
	CHECK(two_lanes_end(&a, a10, a11, 10) && lanes_at(&a, a10, &has) == 2 && has &&
	      !kshim_watched, "the word said on hop 11: it went");
	no_harm(&a, &b, 0);
	fini(&a, &b);

	pair(&a, &b, true, false);
	two_lanes_up(&a, &b, 1, &a10, &a11);
	CHECK(!two_lanes_end(&a, a10, a11, 10) && lanes_at(&a, a10, &has) == 1 && has &&
	      kshim_watched == 1, "the word said on hop 10 only: hop 11 stayed");
	no_harm(&a, &b, 0);
	fini(&a, &b);
	kshim_watch = NULL;
}

/*
 * The second lane holds frames when its owner leaves (queued toward a peer with no path on hop 11,
 * as on an AMD router): it is parked with them, not torn down (R2), with the warning, in either
 * order of the releases; nothing is deactivated over them. Once the peer makes hop 11 again and
 * takes them, it is an ordinary parked lane: it stays.
 */
static void t_keep_one_pending(void)
{
	char want[768];
	struct lcore_lane *a10, *a11, *b11;
	struct end a, b;
	unsigned int first;
	bool has, kept;
	int warns;
	u32 i;

	kshim_watch = KEEP_ONE_GONE;
	for (first = 10; first <= 11; first++) {
		kshim_watched = 0;
		pair(&a, &b, true, false);
		two_lanes_up(&a, &b, 0, &a10, &a11);
		for (i = 0; i < 3; i++)
			CHECK(send1(a11, 1 + i) == 0, "a's frame %u on hop 11", i);
		spin(&a, &b, 1);
		CHECK(lcore_tx_pending(a11) == 3, "not queued: %u", lcore_tx_pending(a11));
		snprintf(want, sizeof(want),
			 "rdmany_tb: soft0: lane %u (wire hops 11 out 11 in): parked with 3 "
			 KEEP_ONE_PARKED KEEP_ONE_WHY
			 ", but nothing is deactivated over pending frames. Should the peer have no path on these wire hops any more, the host interface may stay blocked toward it until the reset recipe\n",
			 a11->id);
		warns = kshim_warns;
		kept = two_lanes_end(&a, a10, a11, first);
		CHECK(kept && lanes_at(&a, a10, &has) == 2 && has,
		      "%u first: the lane with frames was not parked beside the kept one", first);
		if (!kept) {
			no_harm(&a, &b, 0);
			fini(&a, &b);
			continue;
		}
		CHECK(a11->state == RDMANY_TB_ST_PARKED && lcore_tx_pending(a11) == 3 &&
		      !kshim_watched && kshim_warns == warns + 1 && said(want, KSHIM_LINES) == 1,
		      "%u first: parked %u, pending %u, warnings %d, last: %s", first, a11->state,
		      lcore_tx_pending(a11), kshim_warns - warns, kshim_last);
		no_harm(&a, &b, 0);
		/* the peer's next process makes hop 11 again and takes them: it stays, parked */
		CHECK(open_hop(&b, &pb2, 11, &b11, NULL) == 0, "b's next process on hop 11");
		spin(&a, &b, 3);
		CHECK(!lcore_tx_pending(a11) && lanes_at(&a, a11, &has) == 2 && has && !kshim_watched,
		      "%u first: the drained lane went, or its frames stayed", first);
		lcore_release(b11);
		spin(&a, &b, 3);
		no_harm(&a, &b, 0);
		fini(&a, &b);
	}
	kshim_watch = NULL;
}

/*
 * What does not change: an owner of a single lane keeps it, on hop 10 or on hop 11; two owners of
 * one lane each, on hops 10 and 11, keep theirs, whichever leaves first (a set per owner); an
 * Intel-like position (keeps nothing) tears both lanes down as before, without the line; the
 * software cable (keeps its lanes, keep_one off by policy) keeps both.
 */
static void t_keep_one_unchanged(void)
{
	struct lcore_lane *a10, *a11, *b10, *b11;
	struct end a, b;
	unsigned int hop;
	bool has;

	kshim_watch = KEEP_ONE_GONE;
	kshim_watched = 0;
	for (hop = 10; hop <= 11; hop++) {
		pair(&a, &b, true, false);
		CHECK(open_hop(&a, &pa, hop, &a10, NULL) == 0 &&
		      open_hop(&b, &pb, hop, &b10, NULL) == 0, "one lane on hop %u", hop);
		talk(&a, &b, a10, b10);
		lcore_release(b10);
		lcore_release(a10);
		CHECK(lanes_at(&a, a10, &has) == 1 && has && a10->state == RDMANY_TB_ST_PARKED,
		      "a single lane on hop %u was not kept", hop);
		no_harm(&a, &b, 0);
		fini(&a, &b);
	}

	for (hop = 10; hop <= 11; hop++) {
		pair(&a, &b, true, false);
		CHECK(open_hop(&a, &p10, 10, &a10, NULL) == 0 &&
		      open_hop(&a, &p11, 11, &a11, NULL) == 0 &&
		      open_hop(&b, &pb, 10, &b10, NULL) == 0 &&
		      open_hop(&b, &pb2, 11, &b11, NULL) == 0, "two owners of one lane each");
		talk(&a, &b, a10, b10);
		talk(&a, &b, a11, b11);
		lcore_release(b10);
		lcore_release(b11);
		/* the owner of hop `hop` leaves first, while the other one holds its lane */
		lcore_release(hop == 10 ? a10 : a11);
		lcore_release(hop == 10 ? a11 : a10);
		CHECK(lanes_at(&a, a11, &has) == 2 && has,
		      "%u first: the other owner's lane on hop 11 went", hop);
		no_harm(&a, &b, 0);
		fini(&a, &b);
	}

	pair(&a, &b, false, false);		/* Intel-like: nothing kept */
	two_lanes_up(&a, &b, 0, &a10, &a11);
	two_lanes_end(&a, a10, a11, 10);
	CHECK(list_empty(&a.sp.pos.lanes), "an Intel-like position kept a lane");
	no_harm(&a, &b, 0);
	fini(&a, &b);

	pair(&a, &b, false, false);
	a.sp.pos.keep_paths = true;		/* the software cable as main.c makes it */
	two_lanes_up(&a, &b, 0, &a10, &a11);
	CHECK(two_lanes_end(&a, a10, a11, 10) && lanes_at(&a, a10, &has) == 2 && has,
	      "the software cable did not keep both");
	no_harm(&a, &b, 0);
	fini(&a, &b);
	CHECK(!kshim_watched, "a keep_one line: %s", kshim_last);
	kshim_watch = NULL;
}

/*
 * One process with two lanes at a, drained, the module parameter at `force`, a's position keeping
 * drained lanes or not (`keep_paths`) and its policy set to `own` beside the held lanes (-1: left
 * as pair() made it, by `amd`): how many of a's lanes stay, and how many keep_one lines.
 */
static void keep_one_case(int force, bool amd, bool keep_paths, int own, unsigned int want_lanes,
			  unsigned int want_lines, const char *what)
{
	struct lcore_lane *a10, *a11;
	struct end a, b;
	unsigned int n;
	bool has;

	kshim_watched = 0;
	lcore_keep_one = force;
	pair(&a, &b, amd, false);
	a.sp.pos.keep_paths = keep_paths;
	two_lanes_up(&a, &b, 0, &a10, &a11);
	if (own >= 0)
		lcore_pos_set_keep_one(&a.sp.pos, own);
	CHECK(own < 0 || a.sp.pos.keep_one == own, "%s: the policy not set beside lanes", what);
	two_lanes_end(&a, a10, a11, 10);
	n = lanes_at(&a, a10, &has);
	CHECK(n == want_lanes && (!want_lanes || has) && kshim_watched == want_lines,
	      "%s: %u lanes, %u lines", what, n, kshim_watched);
	no_harm(&a, &b, 0);
	fini(&a, &b);
	lcore_keep_one = -1;
}

/*
 * The module parameter and the position's policy (what the RDMA device's attribute keep_one
 * sets). Forced 0: an AMD-like position keeps both. Forced 1: the software cable (keeps its lanes,
 * policy off) keeps one; a position that keeps nothing tears both down as before, without the
 * line. Auto: the policy set to 0 beside held lanes keeps both; set to 1 beside them keeps one;
 * and changed between two releases of one owner, it finds that owner's whole set.
 */
static void t_keep_one_policy(void)
{
	struct lcore_lane *a10, *a11;
	struct end a, b;
	bool has;

	kshim_watch = KEEP_ONE_GONE;
	CHECK(lcore_keep_one == -1, "the parameter's default is not auto: %d", lcore_keep_one);
	pair(&a, &b, true, false);
	CHECK(a.sp.pos.keep_one && !b.sp.pos.keep_one, "the defaults: AMD-like on, soft off");
	/* what each new context is told (RDMANY_TB_FEAT_KEEP_ONE): the policy as it acts now */
	CHECK(lcore_pos_keep_one(&a.sp.pos) && !lcore_pos_keep_one(&b.sp.pos),
	      "the feature told to contexts: AMD-like %d, soft %d", lcore_pos_keep_one(&a.sp.pos),
	      lcore_pos_keep_one(&b.sp.pos));
	lcore_keep_one = 0;
	CHECK(!lcore_pos_keep_one(&a.sp.pos), "forced 0: the AMD-like position still says keep_one");
	lcore_keep_one = 1;
	lcore_pos_set_keep_one(&a.sp.pos, false);
	CHECK(lcore_pos_keep_one(&a.sp.pos), "forced 1: a position whose policy is off does not say keep_one");
	CHECK(!lcore_pos_keep_one(&b.sp.pos), "forced 1: a position that keeps nothing says keep_one");
	lcore_keep_one = -1;
	CHECK(!lcore_pos_keep_one(&a.sp.pos), "the policy set to 0: the position still says keep_one");
	lcore_pos_set_keep_one(&a.sp.pos, true);
	fini(&a, &b);
	keep_one_case(0, true, true, -1, 2, 0, "forced 0, an AMD-like position");
	keep_one_case(1, false, true, -1, 1, 1, "forced 1, the software cable");
	keep_one_case(1, false, false, -1, 0, 0, "forced 1, a position that keeps nothing");
	keep_one_case(-1, true, true, 0, 2, 0, "auto, the policy set to 0 beside held lanes");
	keep_one_case(-1, false, true, 1, 1, 1, "auto, the policy set to 1 beside held lanes");

	kshim_watched = 0;
	pair(&a, &b, true, false);
	two_lanes_up(&a, &b, 0, &a10, &a11);
	lcore_pos_set_keep_one(&a.sp.pos, false);
	lcore_release(a10);
	lcore_pos_set_keep_one(&a.sp.pos, true);
	lcore_release(a11);
	CHECK(lanes_at(&a, a10, &has) == 1 && has && kshim_watched == 1,
	      "the policy changed between two releases of one owner: the set was not found");
	no_harm(&a, &b, 0);
	fini(&a, &b);
	kshim_watch = NULL;
}

/*
 * After the teardown, the next process of each end asks for two lanes again: a's adopts the kept
 * lane on hop 10 and claims hop 11 fresh, b's claims both fresh, and both lanes carry frames both
 * ways. At its end the same happens again. A set ends with its owner's last lane: an owner that
 * then holds one lane on hop 11 alone keeps it.
 */
static void t_keep_one_next(void)
{
	struct lcore_lane *a10, *a11, *n10, *n11, *b10, *b11;
	struct end a, b;
	bool ad10 = false, ad11 = true, has;

	kshim_watch = KEEP_ONE_GONE;
	kshim_watched = 0;
	pair(&a, &b, true, false);
	two_lanes_up(&a, &b, 0, &a10, &a11);
	two_lanes_end(&a, a10, a11, 10);
	CHECK(lanes_at(&a, a10, &has) == 1 && has && kshim_watched == 1, "the first process's end");
	CHECK(open_hop(&b, &pb2, 10, &b10, NULL) == 0 && open_hop(&b, &pb2, 11, &b11, NULL) == 0,
	      "b's next process");
	CHECK(open_hop(&a, &pa2, 10, &n10, &ad10) == 0 && ad10 && n10 == a10 &&
	      open_hop(&a, &pa2, 11, &n11, &ad11) == 0 && !ad11 && n11->state == RDMANY_TB_ST_QUIET,
	      "a's next process: adopted %d (hop 10), %d (hop 11)", ad10, ad11);
	talk(&a, &b, n10, b10);
	talk(&a, &b, n11, b11);
	CHECK(send1(n11, 1) == 0 && send1(b11, 1) == 0, "frames on the fresh lane");
	spin(&a, &b, 2);
	CHECK(!lcore_tx_pending(n11) && !lcore_tx_pending(b11), "the fresh lane does not carry frames");
	lcore_release(b10);
	lcore_release(b11);
	lcore_release(n11);			/* while hop 10 is held: it goes at once */
	CHECK(kshim_watched == 2 && lanes_at(&a, n10, &has) == 1 && has,
	      "the next process's hop 11");
	lcore_release(n10);
	/* a later owner of one lane, on hop 11 alone, beside the kept lane of another */
	CHECK(open_hop(&a, &pa, 11, &a11, NULL) == 0 && lanes_at(&a, a10, &has) == 2,
	      "a later hop 11");
	lcore_release(a11);
	CHECK(lanes_at(&a, a11, &has) == 2 && has && kshim_watched == 2,
	      "a single-lane owner's hop 11 went beside another owner's kept lane");
	no_harm(&a, &b, 0);
	fini(&a, &b);
	kshim_watch = NULL;
}

/*
 * The lost-peer path does not change: the peer goes under a process with two lanes, nothing
 * pending on hop 10 and 2 frames on hop 11; at the owner's release the drained lost lane goes as
 * before (no line: its owner was told by its status page) and the one with frames is parked lost,
 * as before; no keep_one line. The peer comes back, the lane is revived and its frames leave.
 */
static void t_keep_one_lost(void)
{
	struct lcore_lane *a10, *a11, *b10, *b11;
	struct end a, b;
	bool has;
	u32 i;

	kshim_watch = "(keep_one)";
	kshim_watched = 0;
	pair(&a, &b, true, false);
	model_now = 2000000;
	CHECK(open_hop(&a, &pa, 10, &a10, NULL) == 0 && open_hop(&a, &pa, 11, &a11, NULL) == 0 &&
	      open_hop(&b, &pb, 10, &b10, NULL) == 0 && open_hop(&b, &pb, 11, &b11, NULL) == 0,
	      "open");
	talk(&a, &b, a10, b10);
	talk(&a, &b, a11, b11);
	a.sp.tx_hold = true;
	for (i = 0; i < 2; i++)
		CHECK(send1(a11, 1 + i) == 0, "a's frame %u on hop 11", i);
	soft_cable_set(&a.sp, false);
	CHECK(a10->lost && a11->lost && lcore_tx_pending(a11) == 2, "not lost with the frames");
	lcore_release(b10);
	lcore_release(b11);
	lcore_release(a10);
	lcore_release(a11);
	a.sp.tx_hold = false;
	CHECK(lanes_at(&a, a11, &has) == 1 && has && a11->lost &&
	      a11->state == RDMANY_TB_ST_PARKED && lcore_tx_pending(a11) == 2,
	      "the lost lane with frames is not parked lost alone");
	CHECK(!kshim_watched, "a keep_one line on the lost-peer path: %s", kshim_last);
	if (!has) {
		fini(&a, &b);
		kshim_watch = NULL;
		return;
	}
	soft_cable_set(&a.sp, true);
	lcore_pos_janitor(&a.sp.pos);
	CHECK(!a11->lost && a11->paths_on, "not revived");
	CHECK(open_hop(&b, &pb2, 11, &b11, NULL) == 0, "b's next process on hop 11");
	spin(&a, &b, 3);
	CHECK(!lcore_tx_pending(a11), "the revived lane's frames did not leave");
	lcore_release(b11);
	spin(&a, &b, 3);
	CHECK(!kshim_watched, "a keep_one line after the revival: %s", kshim_last);
	no_harm(&a, &b, 0);
	fini(&a, &b);
	kshim_watch = NULL;
}

static unsigned int released;
static void orphan_release(struct lcore_orphan *o) { (void)o; released++; }

/* Registered memory outlives its owner until the rings have turned. */
static void t_orphans(void)
{
	struct end a, b;
	struct lcore_orphan o1 = { .release = orphan_release }, o2 = { .release = orphan_release };
	struct lcore_orphan o3 = { .release = orphan_release };
	u32 n;

	pair(&a, &b, false, false);
	released = 0;
	CHECK(open_lane(&a, &a, NULL) == 0, "open a");
	CHECK(open_lane(&b, &b, NULL) == 0, "open b");
	CHECK(send1(a.ln, 0) == 0, "probe");
	spin(&a, &b, 2);
	CHECK(send1(b.ln, 0) == 0, "answer");
	spin(&a, &b, 2);
	/* every descriptor of a was written by the kernel from buffer slots: nothing to keep */
	CHECK(!lcore_orphan_add(a.ln, &o1), "an orphan was kept on a lane whose descriptors are all the kernel's");
	/* a takes its descriptors over: from now on a region may be under any of the 62 posted */
	CHECK(lcore_unlock(a.ln, RDMANY_TB_UNLOCKED_DESC) == 0, "unlock a");
	CHECK(lcore_orphan_add(a.ln, &o1), "the orphan was not kept");
	spin(&a, &b, 3);
	CHECK(released == 0, "released with receive descriptors still posted");
	for (n = 0; n < 30; n++)
		CHECK(send1(b.ln, 1 + n) == 0, "b sends %u", n);
	spin(&a, &b, 2);
	CHECK(released == 0, "released after 30 of 62");
	CHECK(lcore_orphan_add(a.ln, &o2), "second orphan");	/* 32 posted now */
	for (n = 0; n < 32; n++)
		CHECK(send1(b.ln, 31 + n) == 0, "b sends %u", 30 + n);
	spin(&a, &b, 2);
	CHECK(released == 2, "released %u after the ring's posted descriptors were all used", released);
	/* a gives descriptors back (it writes them itself now) and stops with a third orphan: released at the stop */
	for (n = 0; n < 8; n++) {
		a.ln->krx.d[(a.ln->krx.head + n) % 64].addr = soft_hw_ops.slot_addr(a.ln, false, n);
		a.ln->krx.d[(a.ln->krx.head + n) % 64].word = RDMANY_TB_D_POSTED;
	}
	CHECK(lcore_kick(a.ln, RDMANY_TB_RING_RX, (a.ln->krx.head + 8) % 64) == 0, "kick of 8 receive descriptors");
	CHECK(lcore_orphan_add(a.ln, &o3), "third orphan");
	lcore_release(a.ln);
	CHECK(released == 3, "not released when the rings stopped: %u", released);
	lcore_release(b.ln);
	spin(&a, &b, 2);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/*
 * A model of the front end's pinned pages (ibdev.c: struct rdmanyk_pin, rdmanyk_pin_put()) and of the
 * RDMA device they were registered through: the device's memory goes with its last reference;
 * the registration holds one until the device is unregistered, the pages another until they are
 * released, and their release reads the device first (ib_umem_release() reads its DMA device).
 * The model compiles linkcore.c, not ibdev.c: this is the reference protocol in ibdev.c's shape, run
 * through the core's orders. A read of the device after its memory went is ASan's to report.
 */
struct mdev {
	int refs;
	int dma;
};

struct mpin {
	struct lcore_orphan o;
	struct mdev *dev;
	unsigned int released;
};

static unsigned int mdev_freed;

static void mdev_put(struct mdev *d)
{
	if (!--d->refs) {
		free(d);
		mdev_freed++;
	}
}

static void mpin_release(struct lcore_orphan *o)
{
	struct mpin *p = container_of(o, struct mpin, o);

	CHECK(p->dev->dma == 0x42, "the pages' release read the device wrong");
	p->released++;
	mdev_put(p->dev);
}

/*
 * Pinned pages outlive the RDMA device: a region deregistered while a lane of its context can
 * still reach it is held by the lane, the context goes and the lane is kept, and the module's
 * exit or an unbind then ends the position in its order: the RDMA device, the slow work, the
 * lanes. The pages go only when the position's end stops the lane's rings, before it returns,
 * and the device's memory goes with their reference, not before.
 */
static void t_orphan_outlives_device(void)
{
	struct mdev *dev = calloc(1, sizeof(*dev));
	struct mpin pin = { .o.release = mpin_release };
	unsigned int freed = mdev_freed;
	struct lcore_lane *ln;
	struct end a, b;

	pair(&a, &b, false, false);
	a.sp.pos.keep_paths = true;
	dev->refs = 1;				/* the registration's */
	dev->dma = 0x42;
	CHECK(open_lane(&a, &a, NULL) == 0 && open_lane(&b, &b, NULL) == 0, "open");
	CHECK(send1(a.ln, 0) == 0, "probe");
	spin(&a, &b, 2);
	CHECK(send1(b.ln, 0) == 0, "answer");
	spin(&a, &b, 2);
	CHECK(lcore_unlock(a.ln, RDMANY_TB_UNLOCKED_DESC) == 0, "unlock a");
	/* registered (the pages take their reference), then deregistered under a's descriptors */
	pin.dev = dev;
	dev->refs++;
	CHECK(lcore_orphan_add(a.ln, &pin.o), "the pages were not kept by the lane");
	/* the context goes: its lane is kept with the pages; b sends nothing that frees them */
	lcore_release(a.ln);
	a.ln = NULL;
	spin(&a, &b, 3);
	ln = lane_of(&a);
	CHECK(ln && ln->state == RDMANY_TB_ST_PARKED && ln->norphans == 1 && !pin.released,
	      "the kept lane does not hold the pages");
	/* rdmanyk_ibdev_del(): the registration's reference goes, the pages' keeps the memory */
	mdev_put(dev);
	CHECK(mdev_freed == freed, "the device's memory went under the pages");
	lcore_pos_destroy(&a.sp.pos);
	CHECK(pin.released == 1, "the pages were released %u times by the position's end",
	      pin.released);
	CHECK(mdev_freed == freed + 1, "the device's memory did not go with the pages' reference");
	lcore_release(b.ln);
	spin(&a, &b, 2);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* The host interface goes away under an owner. */
static void t_destroy(void)
{
	struct end a, b;
	unsigned int z = zaps_all;

	pair(&a, &b, false, false);
	CHECK(open_lane(&a, &a, NULL) == 0, "open");
	lcore_pos_destroy(&a.sp.pos);
	CHECK(zaps_all == z + 1, "the owner's mappings were not taken back");
	CHECK(a.ln->state == RDMANY_TB_ST_DESTROYED, "state %u", a.ln->state);
	CHECK(send1(a.ln, 0) == -ESHUTDOWN, "post on a destroyed lane");
	lcore_release(a.ln);
	CHECK(list_empty(&a.sp.pos.lanes), "lane left");
	{
		struct rdmany_tb_claim rq = { .ring_size = 64 };
		struct lcore_lane *ln;
		bool ad;

		CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &ln, &ad) == -ENETDOWN, "a claim on a dead position");
	}
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* A claim whose outgoing hop is one lane's and incoming hop another's is refused, also a fresh one,
 * which would otherwise tear the drained one down and make a lane beside the other. */
/* (The lane on hops 8 is released: of one owner's lanes the AMD-like end keeps the lowest.) */
static void t_two_lanes(void)
{
	struct rdmany_tb_claim ra = { .ring_size = 16, .hop_out = 8, .hop_in = 8 };
	struct rdmany_tb_claim rb = { .ring_size = 16, .hop_out = 9, .hop_in = 9 };
	struct rdmany_tb_claim rx = { .ring_size = 16, .hop_out = 8, .hop_in = 9 };
	struct end a, b;
	struct lcore_lane *la, *lb, *lx;
	bool ad;

	pair(&a, &b, true, false);		/* keeps a drained lane */
	CHECK(lcore_claim(&a.sp.pos, &ra, &a, false, &la, &ad) == 0 && lcore_start(la) == 0 &&
	      post_rx_all(la) == 0 && lcore_paths(la) == 0, "lane on hops 8");
	CHECK(lcore_claim(&a.sp.pos, &rb, &a, false, &lb, &ad) == 0 && lcore_start(lb) == 0 &&
	      post_rx_all(lb) == 0 && lcore_paths(lb) == 0, "lane on hops 9");
	lcore_release(la);			/* drained: kept, parked */
	CHECK(lane_of(&a) == la && la->state == RDMANY_TB_ST_PARKED &&
	      la->node.next != &a.sp.pos.lanes, "the drained lane was not kept");
	CHECK(lcore_claim(&a.sp.pos, &rx, &a, true, &lx, &ad) == -EBUSY && !lx,
	      "a claim of one lane's outgoing hop and another's incoming hop was given");
	CHECK(lcore_claim(&a.sp.pos, &rx, &a, false, &lx, &ad) == -EBUSY && !lx, "the same claim, adopting");
	lcore_release(lb);
	spin(&a, &b, 2);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/*
 * The position's keep_paths, changed while it holds no lane and refused while it holds one (owned,
 * kept and drained, or parked with frames pending): a lane's fate at its owner's release follows
 * the value of that moment.
 */
static void t_keep_paths_set(void)
{
	struct end a, b;
	struct lcore_lane *ln;
	bool adopted;

	pair(&a, &b, false, false);
	CHECK(!a.sp.pos.keep_paths, "the software cable's default");
	CHECK(lcore_pos_set_keep_paths(&a.sp.pos, true) == 0 && a.sp.pos.keep_paths,
	      "set with no lane");
	CHECK(open_lane(&a, &a, NULL) == 0, "open");
	CHECK(lcore_pos_set_keep_paths(&a.sp.pos, false) == -EBUSY && a.sp.pos.keep_paths,
	      "changed while a lane is owned");
	lcore_release(a.ln);
	a.ln = NULL;
	ln = lane_of(&a);
	CHECK(ln && ln->state == RDMANY_TB_ST_PARKED && !lcore_tx_pending(ln),
	      "the drained lane was not kept");
	CHECK(lcore_pos_set_keep_paths(&a.sp.pos, false) == -EBUSY && a.sp.pos.keep_paths,
	      "changed while a kept lane is parked");
	CHECK(lcore_teardown_parked(&a.sp.pos, RDMANY_TB_DEFAULT_HOP, RDMANY_TB_DEFAULT_HOP) == 0 &&
	      list_empty(&a.sp.pos.lanes), "root's teardown of the kept, drained lane");
	/* 0: a lane whose owner leaves with nothing pending is torn down */
	CHECK(lcore_pos_set_keep_paths(&a.sp.pos, false) == 0 && !a.sp.pos.keep_paths, "set to 0");
	CHECK(open_lane(&a, &a, NULL) == 0, "open under 0");
	lcore_release(a.ln);
	a.ln = NULL;
	CHECK(list_empty(&a.sp.pos.lanes), "a drained lane outlived its owner under 0");
	/* 1: it is kept, and the next claim adopts it */
	CHECK(lcore_pos_set_keep_paths(&a.sp.pos, true) == 0 && a.sp.pos.keep_paths, "set to 1");
	CHECK(open_lane(&a, &a, NULL) == 0, "open under 1");
	lcore_release(a.ln);
	ln = lane_of(&a);
	CHECK(ln && ln->state == RDMANY_TB_ST_PARKED, "a drained lane was torn down under 1");
	CHECK(open_lane(&a, &a, &adopted) == 0 && adopted && a.ln == ln,
	      "the kept lane was not adopted");
	lcore_release(a.ln);
	a.ln = NULL;
	CHECK(lcore_teardown_parked(&a.sp.pos, RDMANY_TB_DEFAULT_HOP, RDMANY_TB_DEFAULT_HOP) == 0,
	      "root's teardown");
	/*
	 * under 0, a lane parked with a frame pending (queued toward an end with no lane) refuses it
	 * too, and goes once the frame has left
	 */
	CHECK(lcore_pos_set_keep_paths(&a.sp.pos, false) == 0, "set to 0 again");
	a.sp.drop_no_path = false;
	CHECK(open_lane(&a, &a, NULL) == 0 && send1(a.ln, 0) == 0, "a's frame toward nobody");
	spin(&a, &b, 2);
	CHECK(lcore_tx_pending(a.ln) == 1, "the frame is not queued: %u", lcore_tx_pending(a.ln));
	lcore_release(a.ln);
	a.ln = NULL;
	ln = lane_of(&a);
	CHECK(ln && ln->state == RDMANY_TB_ST_PARKED && lcore_tx_pending(ln) == 1,
	      "not parked with its frame");
	CHECK(lcore_pos_set_keep_paths(&a.sp.pos, true) == -EBUSY && !a.sp.pos.keep_paths,
	      "changed while a lane is parked with a frame pending");
	CHECK(open_lane(&b, &b, NULL) == 0, "b opens");
	spin(&a, &b, 2);
	CHECK(list_empty(&a.sp.pos.lanes), "the drained lane stayed under 0");
	CHECK(lcore_pos_set_keep_paths(&a.sp.pos, true) == 0, "set once the lane went");
	lcore_release(b.ln);
	spin(&a, &b, 2);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/*
 * The posts the kernel counts on a lane's status page (what the device's stall attribute shows)
 * are the lane's: a kept lane's counts survive its parking and its adoption, and go on from there.
 */
static void t_posted_adopted(void)
{
	unsigned long long tx, rx;
	struct lcore_lane *ln;
	struct end a, b;
	bool adopted;

	pair(&a, &b, false, false);
	a.sp.pos.keep_paths = true;
	CHECK(open_lane(&a, &a, NULL) == 0 && open_lane(&b, &b, NULL) == 0, "open");
	CHECK(send1(a.ln, 0) == 0, "probe");
	spin(&a, &b, 2);
	CHECK(send1(b.ln, 0) == 0, "answer");
	spin(&a, &b, 2);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD && send1(a.ln, 1) == 0 && send1(a.ln, 2) == 0,
	      "a's two frames");
	spin(&a, &b, 2);
	tx = a.ln->status->tx_posted;
	rx = a.ln->status->rx_posted;
	CHECK(tx == 3 && rx == 63, "a's counts before its release: %llu and %llu", tx, rx);
	ln = a.ln;
	lcore_release(a.ln);
	a.ln = NULL;
	spin(&a, &b, 3);
	CHECK(lane_of(&a) == ln && ln->state == RDMANY_TB_ST_PARKED, "not kept");
	CHECK(open_lane(&a, &a, &adopted) == 0 && adopted && a.ln == ln, "not adopted");
	CHECK(a.ln->status->tx_posted == tx && a.ln->status->rx_posted == rx,
	      "the counts did not survive the adoption: %llu and %llu", a.ln->status->tx_posted,
	      a.ln->status->rx_posted);
	CHECK(send1(a.ln, 3) == 0 && a.ln->status->tx_posted == tx + 1,
	      "the adopter's post was not counted on: %llu", a.ln->status->tx_posted);
	spin(&a, &b, 2);
	lcore_release(a.ln);
	lcore_release(b.ln);
	spin(&a, &b, 2);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

static void t_limits(void)
{
	struct end a, b;
	struct lcore_lane *ln[RDMANY_TB_MAX_LANES + 1];
	bool ad;
	u32 i;

	pair(&a, &b, false, false);
	for (i = 0; i < RDMANY_TB_MAX_LANES; i++) {
		struct rdmany_tb_claim rq = { .ring_size = 16, .hop_out = 8 + i, .hop_in = 8 + i };

		CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &ln[i], &ad) == 0, "lane %u", i);
	}
	{
		struct rdmany_tb_claim rq = { .ring_size = 16, .hop_out = 8, .hop_in = 8 };
		struct rdmany_tb_claim r5 = { .ring_size = 16, .hop_out = 14, .hop_in = 14 };
		struct rdmany_tb_claim bad = { .ring_size = 8 };

		CHECK(lcore_claim(&a.sp.pos, &rq, &b, false, &ln[4], &ad) == -EBUSY, "a held lane was given twice");
		CHECK(lcore_claim(&a.sp.pos, &r5, &a, false, &ln[4], &ad) == -ENOSPC, "a fifth lane");
		CHECK(lcore_claim(&a.sp.pos, &bad, &a, false, &ln[4], &ad) == -EINVAL, "a ring of 8");
	}
	CHECK(send1(ln[0], 0) == -ESHUTDOWN, "a frame before the rings run");
	CHECK(lcore_start(ln[0]) == 0, "start");
	CHECK(send1(ln[0], 0) == -ENOTCONN, "a frame before the paths");
	for (i = 0; i < RDMANY_TB_MAX_LANES; i++)
		lcore_release(ln[i]);
	CHECK(list_empty(&a.sp.pos.lanes), "lanes left");
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* ---- the automatic reset ------------------------------------------------------------------ */

/*
 * The reset work, as the kernel's work item runs it: steps until it has nothing more to do (or
 * `max` ms), the clock moved by each step's delay. Returns the time it took.
 */
static u64 reset_run(struct lcore_ctl *ctl, u64 max)
{
	unsigned int next;
	u64 t = 0;

	while (t <= max && (next = lcore_ctl_reset_step(ctl))) {
		model_now += next;
		t += next;
	}
	return t;
}

/* a reading asks, as the core's own do (lcore_reset_ask(), static there): white box */
static void ask_as(struct lcore_ctl *ctl, struct lcore_pos *pos, u32 kind, const char *why)
{
	ctl->reset.state = LCORE_RESET_ASKED;
	ctl->reset.kind = kind;
	ctl->reset.pos = pos;
	snprintf(ctl->reset.why, sizeof(ctl->reset.why), "%s", why);
}

/* a, AMD-like with the fault and the policy `level`, judged stuck after root's teardown */
static void stuck_with(struct end *a, struct end *b, u32 level)
{
	pair(a, b, true, false);
	a->sp.pos.auto_reset = level;
	model_now = 1000;
	fault_then_lanes(a, b, true, true);
	watch_run(a, b, 4 * lcore_stuck_ms, true);
	CHECK(a->sp.ctl.stuck && lcore_tx_pending(a->ln) == 1, "no verdict, or a's answer left");
}

/* the end of a trial whose lanes the test still owns */
static void reset_fini(struct end *a, struct end *b)
{
	if (a->ln)
		lcore_release(a->ln);
	if (b->ln)
		lcore_release(b->ln);
	a->ln = NULL;
	b->ln = NULL;
	spin(a, b, 2);
	fini(a, b);
}

#define BECAUSE_STUCK "(auto_reset=2, because its transmit side was judged stuck (lane "
#define STOPPED_UNTIL "it stays stopped (ports DOWN, new lanes refused) until root clears the mark " \
	"(the RDMA device's attribute auto_reset: clear) or the module is reloaded. The manual recipe, as " \
	"root, once no process uses its devices: (1) rmmod rdmany_tb; (2) load rdmany_tb again (a software " \
	"cable: there is no function to reset)"

/* Policy 0, the default: the verdict as before, nothing asked, the reset work does nothing. */
static void t_reset_off(void)
{
	unsigned int arms, ev = uevents;
	struct end a, b;
	int warns;

	pair(&a, &b, true, false);
	model_now = 1000;
	CHECK(!a.sp.pos.auto_reset && a.sp.ctl.ops, "the software cable's default policy, or no fake controller");
	fault_then_lanes(&a, &b, true, true);
	warns = kshim_warns;
	arms = reset_arms;
	watch_run(&a, &b, 4 * lcore_stuck_ms, true);
	CHECK(a.sp.ctl.stuck && kshim_warns == warns + 1, "the verdict alone was not said: %d lines",
	      kshim_warns - warns);
	CHECK(reset_arms == arms && a.sp.ctl.reset.state == LCORE_RESET_IDLE, "asked under policy 0");
	CHECK(lcore_ctl_reset_step(&a.sp.ctl) == 0 && !a.sp.unbinds && uevents == ev && kshim_warns == warns + 1,
	      "the reset work did something under policy 0");
	reset_fini(&a, &b);
}

/*
 * Policy 1: the verdict asks; the request goes out with one line and nothing else is done; a second
 * reading within the rate limit is not asked for again; past it, it is.
 */
static void t_reset_ask(void)
{
	unsigned int arms, ev = uevents;
	struct end a, b;
	int warns;

	pair(&a, &b, true, false);
	a.sp.pos.auto_reset = 1;
	model_now = 1000;
	fault_then_lanes(&a, &b, true, true);
	arms = reset_arms;
	watch_run(&a, &b, 4 * lcore_stuck_ms, true);
	CHECK(a.sp.ctl.stuck && reset_arms == arms + 1 && a.sp.ctl.reset.state == LCORE_RESET_ASKED &&
	      a.sp.ctl.reset.kind == LCORE_READ_STUCK, "the verdict did not ask: %u arms, state %u",
	      reset_arms - arms, a.sp.ctl.reset.state);
	warns = kshim_warns;
	reset_run(&a.sp.ctl, 60000);
	CHECK(uevents == ev + 1 && !strcmp(uevent_last, "RDMANY_RESET_REQUEST=soft0 RDMANY_RESET_READING=stuck"),
	      "the request: %u, %s", uevents - ev, uevent_last);
	CHECK(kshim_warns == warns + 1 &&
	      strstr(kshim_last, "rdmany_tb: soft0: auto reset of soft0 asked for (auto_reset=1) because its transmit side was judged stuck (lane ") &&
	      strstr(kshim_last, "after a deactivation over pending frames): the uevent RDMANY_RESET_REQUEST=soft0 RDMANY_RESET_READING=stuck went out on rdmany0; this module does nothing more about it"),
	      "the line: %s", kshim_last);
	CHECK(!a.sp.unbinds && !a.sp.resets && !a.sp.binds && a.sp.ctl.reset.state == LCORE_RESET_IDLE &&
	      !a.sp.ctl.reset.run && !a.sp.ctl.reset.mark, "more than a request under policy 1");
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's reading");
	reset_run(&a.sp.ctl, 60000);
	CHECK(uevents == ev + 1 &&
	      strstr(kshim_last, "auto reset of soft0 not asked for again (a trial's reading): a request went out ") &&
	      strstr(kshim_last, "ms ago, and at most one goes out per function per 600000 ms"),
	      "asked again within the rate limit: %s", kshim_last);
	model_now += LCORE_RESET_RATE_MS;
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's reading");
	reset_run(&a.sp.ctl, 60000);
	CHECK(uevents == ev + 2 && strstr(uevent_last, "RDMANY_RESET_READING=stall"),
	      "not asked again past the rate limit: %s", uevent_last);
	reset_fini(&a, &b);
}

/*
 * Policy 2, the stuck verdict: the attempt begins (ports DOWN), its lanes are told, no user, unbind,
 * reset, bind, each said; the position ends with the unbind (its owned lane destroyed, the other end
 * sees its host go) and comes back; the closing line; the router works again and a new exchange
 * passes.
 */
static void t_reset_run(void)
{
	unsigned int downs, events;
	struct end a, b;
	u64 t;

	stuck_with(&a, &b, 2);
	CHECK(a.sp.stuck && a.sp.ctl.reset.state == LCORE_RESET_ASKED, "not asked");
	kshim_watch = "auto reset of soft0";
	kshim_watched = 0;
	downs = port_downs;
	events = port_events;
	t = reset_run(&a.sp.ctl, 120000);
	CHECK(a.sp.unbinds == 1 && a.sp.resets == 1 && a.sp.binds == 1, "the three steps: %lu, %lu, %lu",
	      a.sp.unbinds, a.sp.resets, a.sp.binds);
	CHECK(kshim_watched == 5, "the beginning, the lanes told and the three steps: %u lines", kshim_watched);
	CHECK(strstr(kshim_last, "rdmany_tb: soft0: soft0 was reset by this module (auto_reset=2) because its transmit side was judged stuck (lane ") &&
	      strstr(kshim_last, "): unbind, function reset, bind, done in 0.") &&
	      strstr(kshim_last, " s; its peer is back; no process used it"), "the closing line: %s", kshim_last);
	CHECK(t <= LCORE_RESET_POLL_MS, "the closing line came %llu ms after the bind", t);
	CHECK(!a.sp.stuck && !a.sp.ctl.stuck && !a.sp.ctl.reset.run && !a.sp.ctl.reset.mark &&
	      a.sp.ctl.reset.state == LCORE_RESET_IDLE && !lcore_pos_stuck(&a.sp.pos),
	      "after the reset: router stuck %d, verdict %d, run %d, mark %d", a.sp.stuck, a.sp.ctl.stuck,
	      a.sp.ctl.reset.run, a.sp.ctl.reset.mark);
	CHECK(a.ln->state == RDMANY_TB_ST_DESTROYED && b.ln->lost,
	      "the owned lane did not end with the unbind, or the other end did not see the host go");
	CHECK(a.sp.pos.present && b.sp.pos.present && port_downs > downs && port_events > events + 1,
	      "the hosts are not back, or no port event: %u DOWN of %u", port_downs - downs, port_events - events);
	kshim_watch = NULL;
	lcore_release(a.ln);
	lcore_release(b.ln);
	a.ln = NULL;
	b.ln = NULL;
	spin(&a, &b, 3);
	CHECK(list_empty(&a.sp.pos.lanes) && list_empty(&b.sp.pos.lanes), "lanes left after the reset");
	hello2(&a, &b);
	CHECK(!a.sp.stuck && !a.sp.ctl.stuck && !lcore_tx_pending(a.ln), "the reset router does not send");
	reset_fini(&a, &b);
}

/*
 * The users of the RDMA devices: awaited 30 s (no new context meanwhile), the attempt gives up with
 * them still there, and the controller stays stopped by its mark until root clears it; users who
 * leave within the wait let it run, and the closing line says they had.
 */
static void t_reset_users(void)
{
	struct rdmany_tb_claim rq = { .ring_size = 64, .hop_out = 11, .hop_in = 11 };
	unsigned int n, i, events, downs;
	struct lcore_reset_info info;
	struct lcore_lane *got;
	struct end a, b;
	int warns;
	bool ad;
	u64 t;

	stuck_with(&a, &b, 2);
	model_users_pos = &a.sp.pos;
	model_users = 2;
	n = lcore_ctl_reset_step(&a.sp.ctl);
	CHECK(n == LCORE_RESET_POLL_MS && a.sp.ctl.reset.state == LCORE_RESET_USERS && a.sp.ctl.reset.run &&
	      lcore_pos_reset_closing(&a.sp.pos), "the users are not awaited: %u, state %u", n,
	      a.sp.ctl.reset.state);
	CHECK(strstr(kshim_last, "rdmany_tb: soft0: auto reset of soft0: 2 processes have its RDMA devices open; they are awaited up to 30000 ms before the unbind, which waits for each (under the default lost-link policy they stop at the port's DOWN)"),
	      "the wait's line: %s", kshim_last);
	lcore_pos_reset_info(&a.sp.pos, &info);
	CHECK(info.level == 2 && !strcmp(info.state, "users") && !info.mark && !info.reset_ever,
	      "the state shown: %u %s %d", info.level, info.state, info.mark);
	warns = kshim_warns;
	t = reset_run(&a.sp.ctl, 60000);
	CHECK(t >= LCORE_RESET_USERS_MS - LCORE_RESET_POLL_MS && t <= LCORE_RESET_USERS_MS + 1000,
	      "gave up after %llu ms", t);
	CHECK(kshim_warns == warns + 1 &&
	      strstr(kshim_last, "the automatic reset of soft0 " BECAUSE_STUCK) &&
	      strstr(kshim_last, ") gave up: 2 processes still have its RDMA devices open after 30000 ms, and nothing was unbound or reset. It stays stopped") &&
	      strstr(kshim_last, "(a software cable: there is no function to reset)"), "the line: %s", kshim_last);
	CHECK(!a.sp.unbinds && a.sp.ctl.reset.mark && !a.sp.ctl.reset.run &&
	      a.sp.ctl.reset.state == LCORE_RESET_IDLE && !lcore_pos_reset_closing(&a.sp.pos),
	      "after the give-up: %lu unbinds, mark %d, run %d", a.sp.unbinds, a.sp.ctl.reset.mark,
	      a.sp.ctl.reset.run);
	a.sp.ctl.stuck = false;			/* whatever the verdict: the mark stops it */
	CHECK(lcore_pos_stuck(&a.sp.pos) && lcore_claim(&a.sp.pos, &rq, &a, false, &got, &ad) == -ENETDOWN,
	      "the mark did not keep the position stopped");
	events = port_events;
	downs = port_downs;
	CHECK(lcore_pos_reset_clear(&a.sp.pos) == 0 && !a.sp.ctl.reset.mark && !lcore_pos_stuck(&a.sp.pos),
	      "root could not clear the mark");
	CHECK(port_events == events + 1 && port_downs == downs, "the clearing's port event: %u, DOWN %u",
	      port_events - events, port_downs - downs);
	CHECK(strstr(kshim_last, "soft0: root cleared the automatic reset's mark: its ports follow its hosts again, and its readings may ask for a reset again (at most one runs per function per 600000 ms)"),
	      "the clearing's line: %s", kshim_last);
	model_users = 0;
	model_users_pos = NULL;
	reset_fini(&a, &b);

	stuck_with(&a, &b, 2);
	model_users_pos = &a.sp.pos;
	model_users = 1;
	n = lcore_ctl_reset_step(&a.sp.ctl);
	for (i = 0; i < 20; i++) {
		model_now += n;
		n = lcore_ctl_reset_step(&a.sp.ctl);
	}
	CHECK(!a.sp.unbinds && a.sp.ctl.reset.state == LCORE_RESET_USERS, "not awaiting its user");
	model_users = 0;
	reset_run(&a.sp.ctl, 60000);
	CHECK(a.sp.unbinds == 1 && !a.sp.ctl.reset.mark &&
	      strstr(kshim_last, "its peer is back; the processes that used it (1 at most) had left at the lost link before the unbind"),
	      "the users left, no reset or no line: %s", kshim_last);
	model_users_pos = NULL;
	reset_fini(&a, &b);
}

/* A process's pinned pages under a descriptor of the controller's lanes: refused, no mark. */
static void t_reset_orphans(void)
{
	struct lcore_orphan o = { .release = orphan_release };
	unsigned int rel = released;
	struct end a, b;
	int warns;

	pair(&a, &b, true, false);
	a.sp.pos.auto_reset = 2;
	model_now = 1000;
	fault_then_lanes(&a, &b, true, true);
	a.ln->mem_seen = true;
	CHECK(lcore_orphan_add(a.ln, &o), "the orphan was not kept");
	watch_run(&a, &b, 4 * lcore_stuck_ms, true);
	CHECK(a.sp.ctl.reset.state == LCORE_RESET_ASKED && a.ln->norphans == 1, "not asked, or the orphan went");
	warns = kshim_warns;
	reset_run(&a.sp.ctl, 60000);
	CHECK(kshim_warns == warns + 1 &&
	      strstr(kshim_last, "auto reset of soft0 refused (its transmit side was judged stuck (lane ") &&
	      strstr(kshim_last, "): 1 regions of a process's pinned pages are still under descriptors of its lanes (lane ") &&
	      strstr(kshim_last, " of soft0 first; orphans in the devices' lanes attribute), and a reset under a process's own pages is not one this module runs. The manual recipe"),
	      "the line: %s", kshim_last);
	CHECK(!a.sp.unbinds && !a.sp.ctl.reset.mark && !a.sp.ctl.reset.run &&
	      a.sp.ctl.reset.state == LCORE_RESET_IDLE, "more than a refusal");
	reset_fini(&a, &b);
	CHECK(released == rel + 1, "the orphan was not released at the end");
}

/*
 * The rate limit: after a success, a reading within 10 minutes stops the controller (its mark),
 * with one line, even once root cleared the mark; past it, with the mark cleared, it runs again.
 */
static void t_reset_rate(void)
{
	unsigned int downs;
	struct end a, b;

	stuck_with(&a, &b, 2);
	reset_run(&a.sp.ctl, 120000);
	CHECK(a.sp.unbinds == 1 && !a.sp.ctl.reset.mark, "the first reset did not run");
	lcore_release(a.ln);
	lcore_release(b.ln);
	a.ln = NULL;
	b.ln = NULL;
	spin(&a, &b, 2);
	model_now += 60000;
	downs = port_downs;
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's second reading");
	reset_run(&a.sp.ctl, 120000);
	CHECK(a.sp.unbinds == 1 && a.sp.ctl.reset.mark && lcore_pos_stuck(&a.sp.pos) && port_downs > downs,
	      "a second reset within the rate limit, or not stopped");
	CHECK(strstr(kshim_last, "auto reset of soft0 refused (a trial's second reading): its last reset began 6") &&
	      strstr(kshim_last, " ms ago, and at most one runs per function per 600000 ms. Its ports are reported DOWN and new lanes are refused until root clears the mark (the RDMA device's attribute auto_reset: clear) or the module is reloaded. The manual recipe"),
	      "the line: %s", kshim_last);
	CHECK(lcore_pos_reset_clear(&a.sp.pos) == 0 && !lcore_pos_stuck(&a.sp.pos), "root could not clear it");
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's second reading");
	reset_run(&a.sp.ctl, 120000);
	CHECK(a.sp.unbinds == 1 && a.sp.ctl.reset.mark, "the mark's clearing lifted the rate limit");
	model_now += LCORE_RESET_RATE_MS;
	CHECK(lcore_pos_reset_clear(&a.sp.pos) == 0, "root could not clear it again");
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's third reading");
	reset_run(&a.sp.ctl, 120000);
	CHECK(a.sp.unbinds == 2 && !a.sp.ctl.reset.mark &&
	      strstr(kshim_last, "soft0 was reset by this module (auto_reset=2) because a trial's third reading: unbind"),
	      "no reset past the rate limit: %s", kshim_last);
	reset_fini(&a, &b);
}

/*
 * One attempt: the function's reset fails, the driver is bound all the same, the controller stays
 * stopped by its mark, the closing line names the step; a later reading is refused, said once,
 * until root clears the mark. A failed unbind does nothing else; a failed bind leaves the position
 * down.
 */
static void t_reset_once(void)
{
	struct rdmany_tb_claim rq = { .ring_size = 64, .hop_out = 11, .hop_in = 11 };
	struct lcore_lane *got;
	struct end a, b;
	int warns;
	bool ad;

	stuck_with(&a, &b, 2);
	a.sp.reset_fail = 1;
	reset_run(&a.sp.ctl, 120000);
	CHECK(a.sp.unbinds == 1 && !a.sp.resets && a.sp.binds == 1 && !a.sp.reset_fail,
	      "unbind %lu, reset %lu, bind %lu", a.sp.unbinds, a.sp.resets, a.sp.binds);
	CHECK(said("auto reset of soft0, step 2: the function's reset failed (-5) after 0 ms; the stock driver is bound again all the same, so that the function keeps its driver", 3) == 1,
	      "the step's line is not there");
	CHECK(strstr(kshim_last, "rdmany_tb: soft0: the automatic reset of soft0 " BECAUSE_STUCK) &&
	      strstr(kshim_last, ") failed at step 2 (the function's reset): " STOPPED_UNTIL),
	      "the closing line: %s", kshim_last);
	CHECK(a.sp.ctl.reset.mark && !a.sp.ctl.stuck && lcore_pos_stuck(&a.sp.pos) &&
	      lcore_claim(&a.sp.pos, &rq, &a, false, &got, &ad) == -ENETDOWN,
	      "not stopped by the mark once the verdict was cleared by the bind");
	lcore_release(a.ln);
	lcore_release(b.ln);
	a.ln = NULL;
	b.ln = NULL;
	spin(&a, &b, 2);
	model_now += LCORE_RESET_RATE_MS + 1000;
	warns = kshim_warns;
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's reading");
	reset_run(&a.sp.ctl, 120000);
	CHECK(a.sp.unbinds == 1 && kshim_warns == warns + 1 &&
	      strstr(kshim_last, "auto reset of soft0 refused (a trial's reading): an earlier automatic reset of it failed, gave up or came too soon, and " STOPPED_UNTIL),
	      "the mark's refusal: %s", kshim_last);
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's reading");
	reset_run(&a.sp.ctl, 120000);
	CHECK(a.sp.unbinds == 1 && kshim_warns == warns + 1, "the mark's refusal was said twice");
	CHECK(lcore_pos_reset_clear(&a.sp.pos) == 0, "root could not clear the mark");
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's reading");
	reset_run(&a.sp.ctl, 120000);
	CHECK(a.sp.unbinds == 2 && a.sp.resets == 1 && !a.sp.ctl.reset.mark, "no attempt once the mark was cleared");
	reset_fini(&a, &b);

	stuck_with(&a, &b, 2);
	a.sp.unbind_fail = 1;
	reset_run(&a.sp.ctl, 120000);
	CHECK(!a.sp.unbinds && !a.sp.resets && !a.sp.binds && a.sp.ctl.reset.mark &&
	      said("auto reset of soft0, step 1: the stock driver's unbind failed (-16) after 0 ms: the function still has a driver", 2) == 1 &&
	      strstr(kshim_last, ") failed at step 1 (the unbind): it stays stopped"),
	      "a failed unbind: %s", kshim_last);
	reset_fini(&a, &b);

	stuck_with(&a, &b, 2);
	a.sp.bind_fail = 1;
	reset_run(&a.sp.ctl, 120000);
	CHECK(a.sp.unbinds == 1 && a.sp.resets == 1 && !a.sp.binds && a.sp.ctl.reset.mark && a.sp.pos.dead &&
	      said("auto reset of soft0, step 3: the stock driver could not be bound again (-19) after 0 ms: the function has no driver", 2) == 1 &&
	      strstr(kshim_last, ") failed at step 3 (the bind): it stays stopped"),
	      "a failed bind: %s", kshim_last);
	reset_fini(&a, &b);
}

/*
 * Only a controller this module may reset: the back end refuses (not bound to the stock driver), no
 * position of ours attached to it any more, another of its positions at policy 0. Each: one line,
 * nothing done.
 */
static void t_reset_not_ours(void)
{
	struct end a, b, c, d;

	stuck_with(&a, &b, 2);
	a.sp.reset_refuse = "its driver is none, not thunderbolt";
	reset_run(&a.sp.ctl, 60000);
	CHECK(!a.sp.unbinds && !a.sp.ctl.reset.mark && !a.sp.ctl.reset.run &&
	      a.sp.ctl.reset.state == LCORE_RESET_IDLE &&
	      strstr(kshim_last, "auto reset of soft0 refused (its transmit side was judged stuck (lane ") &&
	      strstr(kshim_last, "): its driver is none, not thunderbolt (-1)"), "the back end's refusal: %s",
	      kshim_last);
	a.sp.reset_refuse = NULL;
	lcore_pos_detach(&a.sp.pos);
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's reading");
	reset_run(&a.sp.ctl, 60000);
	CHECK(!a.sp.unbinds &&
	      strstr(kshim_last, "auto reset of soft0 not run (a trial's reading): no position of this module is attached to it any more"),
	      "a controller with no position: %s", kshim_last);
	lcore_pos_attach(&a.sp.pos, &a.sp.ctl);
	pair(&c, &d, false, false);
	lcore_pos_detach(&c.sp.pos);
	snprintf(c.sp.pos.where, sizeof(c.sp.pos.where), "soft2");
	/* another port of a's host interface, at policy 0 */
	lcore_pos_attach(&c.sp.pos, &a.sp.ctl);
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's reading");
	reset_run(&a.sp.ctl, 60000);
	CHECK(!a.sp.unbinds &&
	      strstr(kshim_last, "auto reset of soft0 not run (a trial's reading): its position soft2 has auto_reset 0"),
	      "another position at policy 0: %s", kshim_last);
	fini(&c, &d);
	reset_fini(&a, &b);
}

/*
 * A live stall that outlasts two credit syncs asks, not before, once per stall; the reset clears
 * the stalled transmit side. The policy is set through the core's call (as root's attribute does).
 */
static void t_reset_stall(void)
{
	struct end a, b;
	struct lcore_lane *ln;
	unsigned int arms;
	u64 from;
	u32 i;

	pair(&a, &b, false, false);
	CHECK(lcore_pos_set_keep_paths(&a.sp.pos, true) == 0, "keep_paths");
	CHECK(lcore_pos_set_auto_reset(&a.sp.pos, 3) == -EINVAL && lcore_pos_set_auto_reset(&a.sp.pos, 2) == 0 &&
	      a.sp.pos.auto_reset == 2, "the policy's setter");
	model_now = 100000;
	hello2(&a, &b);
	ln = a.ln;
	spin(&a, &b, 1);
	a.sp.tx_hold = true;
	for (i = 0; i < 5; i++)
		CHECK(send1(ln, 1 + i) == 0, "frame %u", i);
	soft_pump(&a.sp);
	arms = reset_arms;
	stall_run(&a, &b, ln, 4000, 4);
	CHECK(ln->stalled, "not stalled");
	from = ln->stall_from;
	while (model_now + 250 < from + LCORE_RESET_STALL_MS)
		stall_run(&a, &b, ln, 250, 4);
	CHECK(reset_arms == arms && a.sp.ctl.reset.state == LCORE_RESET_IDLE, "asked %llu ms into the stall",
	      model_now - from);
	stall_run(&a, &b, ln, 1000, 4);
	CHECK(reset_arms == arms + 1 && a.sp.ctl.reset.state == LCORE_RESET_ASKED &&
	      a.sp.ctl.reset.kind == LCORE_READ_STALL &&
	      strstr(a.sp.ctl.reset.why, "'s transmit side has stood stalled toward a live peer for 26") &&
	      strstr(a.sp.ctl.reset.why, " ms, beyond two credit-sync periods (26000 ms)"),
	      "the stall did not ask: %s", a.sp.ctl.reset.why);
	/* as if the request were over: the same stall asks no more */
	a.sp.ctl.reset.state = LCORE_RESET_IDLE;
	stall_run(&a, &b, ln, 2000, 4);
	CHECK(reset_arms == arms + 1 && a.sp.ctl.reset.state == LCORE_RESET_IDLE, "the same stall asked twice");
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "the stall's reading");
	reset_run(&a.sp.ctl, 120000);
	CHECK(a.sp.unbinds == 1 && !a.sp.tx_hold &&
	      strstr(kshim_last, "soft0 was reset by this module (auto_reset=2) because the stall's reading: unbind, function reset, bind") &&
	      strstr(kshim_last, "its peer is back"), "the stall's reset: %s", kshim_last);
	reset_fini(&a, &b);
}

/*
 * A revival over pending frames whose frames leave only one a second, the peer heard: the reading
 * comes 30 s after the revival, not before, with no stall verdict meanwhile (pull 2's kind).
 */
static void t_reset_revived(void)
{
	struct rdmany_tb_claim rq = { .ring_size = 64 };
	struct rdmany_tb_post_entry e = { .word = 0 };
	unsigned int arms, ev = uevents, i;
	struct end a, b;
	struct lcore_lane *ln;
	u32 slot = 1;
	u64 at;

	pair(&a, &b, true, false);
	a.sp.pos.auto_reset = 1;
	model_now = 1000;
	hello2(&a, &b);
	ln = lost_with(&a, &b, 40);
	soft_cable_set(&a.sp, true);
	model_now += 1000;
	lcore_pos_janitor(&a.sp.pos);
	CHECK(ln && !ln->lost && ln->rs.revived && ln->rs.revived_pending == 40, "not revived over its frames");
	at = model_now;
	CHECK(lane_one_rx(&b.sp.pos, &rq, &b, &b.ln) == 0, "b's lane with one receive descriptor");
	arms = reset_arms;
	for (i = 0; model_now - at < LCORE_RESET_REVIVED_MS - 500; i++) {
		model_now += 250;
		if (i % 4 == 3) {
			e.slot = slot++ % b.ln->rx_slots;
			CHECK(lcore_post(b.ln, RDMANY_TB_RING_RX, 1, &e) == 0, "b's receive descriptor");
			state(b.ln);
			send1(b.ln, 1 + i % 32);
		}
		soft_pump(&a.sp);
		lcore_pos_janitor(&a.sp.pos);
		lcore_pos_janitor(&b.sp.pos);
	}
	CHECK(reset_arms == arms && lcore_tx_pending(ln) > 0 && lcore_tx_pending(ln) < 40 && !ln->stalled,
	      "asked early, the frames did not move or all left, or a stall verdict: pending %u, stalled %d",
	      lcore_tx_pending(ln), ln->stalled);
	for (i = 0; i < 4; i++) {
		model_now += 250;
		soft_pump(&a.sp);
		lcore_pos_janitor(&a.sp.pos);
	}
	CHECK(reset_arms == arms + 1 && a.sp.ctl.reset.state == LCORE_RESET_ASKED &&
	      a.sp.ctl.reset.kind == LCORE_READ_REVIVED &&
	      strstr(a.sp.ctl.reset.why, "'s 40 transmit descriptors pending when its peer came back have not all left within 30000 ms (") &&
	      strstr(a.sp.ctl.reset.why, " still pending), the peer's frames having arrived since"),
	      "the revival did not ask: %s", a.sp.ctl.reset.why);
	reset_run(&a.sp.ctl, 60000);
	CHECK(uevents == ev + 1 && strstr(uevent_last, "RDMANY_RESET_READING=revived"), "the request: %s",
	      uevent_last);
	reset_fini(&a, &b);
}

/* keep_one's residual case: a lane it parked with frames pending, still holding them 30 s later */
static void t_reset_keep_one(void)
{
	struct lcore_lane *a10, *a11;
	unsigned int arms, ev = uevents, i;
	struct end a, b;
	u32 k;

	pair(&a, &b, true, false);
	a.sp.pos.auto_reset = 1;
	model_now = 1000;
	two_lanes_up(&a, &b, 0, &a10, &a11);
	for (k = 0; k < 3; k++)
		CHECK(send1(a11, 1 + k) == 0, "a's frame %u on hop 11", k);
	spin(&a, &b, 1);
	CHECK(two_lanes_end(&a, a10, a11, 10) && a11->rs.kept1 && lcore_tx_pending(a11) == 3,
	      "keep_one did not park the second lane with its frames");
	arms = reset_arms;
	for (i = 0; i < 29; i++) {
		model_now += 1000;
		soft_pump(&a.sp);
		lcore_pos_janitor(&a.sp.pos);
	}
	CHECK(reset_arms == arms, "asked before 30 s");
	model_now += 1500;
	lcore_pos_janitor(&a.sp.pos);
	CHECK(reset_arms == arms + 1 && a.sp.ctl.reset.kind == LCORE_READ_KEEP_ONE &&
	      strstr(a.sp.ctl.reset.why, ", parked by keep_one with transmit descriptors pending toward a peer that has not said it keeps its receive ring, still holds 3 of them 3"),
	      "keep_one's lane did not ask: %s", a.sp.ctl.reset.why);
	reset_run(&a.sp.ctl, 60000);
	CHECK(uevents == ev + 1 && strstr(uevent_last, "RDMANY_RESET_READING=keep_one"), "the request: %s",
	      uevent_last);
	fini(&a, &b);
}

/* a, AMD-like with the policy `level`, its peer gone with 5 frames pending for over 60 s: asked */
static struct lcore_lane *departed(struct end *a, struct end *b, u32 level, bool hazard)
{
	struct lcore_lane *ln;
	unsigned int arms;
	u64 at;

	pair(a, b, true, false);
	a->sp.hazard = hazard;
	a->sp.pos.auto_reset = level;
	model_now = 1000;
	hello2(a, b);
	ln = lost_with(a, b, 5);
	at = model_now;
	arms = reset_arms;
	while (model_now - at < LCORE_RESET_LOST_MS - 1000) {
		model_now += 1000;
		lcore_pos_janitor(&a->sp.pos);
	}
	CHECK(reset_arms == arms, "asked %llu ms after the peer went", model_now - at);
	model_now += 2000;
	lcore_pos_janitor(&a->sp.pos);
	CHECK(reset_arms == arms + 1 && a->sp.ctl.reset.state == LCORE_RESET_ASKED &&
	      a->sp.ctl.reset.kind == LCORE_READ_DEPARTED &&
	      strstr(a->sp.ctl.reset.why, "'s peer went 6") &&
	      strstr(a->sp.ctl.reset.why, " ms ago with 5 transmit descriptors pending and has not been found again"),
	      "the departure did not ask: %s", a->sp.ctl.reset.why);
	return ln;
}

/*
 * A departure over pending frames, the host not found again: the control ring watched; standing,
 * the lighter first step stops the lost lane's rings (an exception to R2) and the host is awaited.
 * Found again: no reset. Not found, the control ring still standing: the full reset, the peer not
 * back at the end. The control ring holding nothing: the host is taken to be away and nothing is
 * done. Policy 1: the request alone.
 */
static void t_reset_departure(void)
{
	unsigned int n, i, ev = uevents, arms;
	struct end a, b;
	struct lcore_lane *ln;

	departed(&a, &b, 2, false);
	a.sp.ctl_wedge = true;
	n = lcore_ctl_reset_step(&a.sp.ctl);
	CHECK(n == LCORE_RESET_POLL_MS && a.sp.ctl.reset.state == LCORE_RESET_CTLWATCH && !a.sp.ctl.reset.run,
	      "the control ring is not watched first");
	for (i = 0; i < 20 && a.sp.ctl.reset.state == LCORE_RESET_CTLWATCH; i++) {
		model_now += n;
		n = lcore_ctl_reset_step(&a.sp.ctl);
	}
	CHECK(i * LCORE_RESET_POLL_MS >= LCORE_RESET_CTL_MS && i * LCORE_RESET_POLL_MS <= LCORE_RESET_CTL_MS + 1000,
	      "the control ring was watched %u ms", i * LCORE_RESET_POLL_MS);
	CHECK(a.sp.ctl.reset.state == LCORE_RESET_LIGHT && a.sp.ctl.reset.run && !lane_of(&a) &&
	      a.sp.pos.lost_dropped == 5 && a.sp.stops_over_pending == 1 && a.sp.paths_off_over_pending == 0,
	      "the lighter first step: state %u, lane %p, dropped %llu", a.sp.ctl.reset.state,
	      (void *)lane_of(&a), a.sp.pos.lost_dropped);
	CHECK(said("its rings stop over 5 pending transmit descriptors, dropped, by the automatic reset's lighter first step: its peer went 6", 3) == 1 &&
	      strstr(kshim_last, "auto reset of soft0, its lighter first step: the rings of 1 lanes whose peer went with frames pending are stopped; the host is awaited up to 10000 ms before the function is reset, as long as its control ring still stands with frames pending"),
	      "the lighter first step's lines: %s", kshim_last);
	model_now += 3000;
	soft_cable_set(&a.sp, true);
	n = lcore_ctl_reset_step(&a.sp.ctl);
	CHECK(!n && a.sp.ctl.reset.state == LCORE_RESET_IDLE && !a.sp.ctl.reset.run && !a.sp.ctl.reset.mark &&
	      !a.sp.unbinds && !lcore_pos_stuck(&a.sp.pos) &&
	      strstr(kshim_last, "soft0 was helped by this module (auto_reset=2) because lane ") &&
	      strstr(kshim_last, ": its lighter first step stopped the rings of 1 lanes whose peer went with frames pending, and the host was found again 3000 ms later; no reset was needed"),
	      "the host's return after the lighter step: %s", kshim_last);
	fini(&a, &b);

	departed(&a, &b, 2, false);
	a.sp.ctl_wedge = true;
	kshim_watch = "still stands with frames pending: unbind, function reset, bind";
	kshim_watched = 0;
	reset_run(&a.sp.ctl, 200000);
	CHECK(kshim_watched == 1 && a.sp.unbinds == 1 && a.sp.resets == 1 && a.sp.binds == 1 && !a.sp.ctl_wedge,
	      "no reset after the lighter step: %u, %lu", kshim_watched, a.sp.unbinds);
	CHECK(strstr(kshim_last, "soft0 was reset by this module (auto_reset=2) because lane ") &&
	      strstr(kshim_last, "its peer is not back 30000 ms after the bind; no process used it") &&
	      !a.sp.ctl.reset.run && !a.sp.ctl.reset.mark, "the closing line: %s", kshim_last);
	kshim_watch = NULL;
	fini(&a, &b);

	ln = departed(&a, &b, 2, false);
	reset_run(&a.sp.ctl, 60000);
	CHECK(!a.sp.ctl.reset.run && a.sp.ctl.reset.state == LCORE_RESET_IDLE && lane_of(&a) == ln && ln->lost &&
	      lcore_tx_pending(ln) == 5 && !a.sp.stops_over_pending &&
	      strstr(kshim_last, "auto reset of soft0 not run (lane ") &&
	      strstr(kshim_last, "): its control ring does not stand still with frames pending (it sends, holds nothing, or cannot be read now), so the host is taken to be away, not the router stuck; nothing is done"),
	      "a host merely away: %s", kshim_last);
	arms = reset_arms;
	for (i = 0; i < 10; i++) {
		model_now += 1000;
		lcore_pos_janitor(&a.sp.pos);
	}
	CHECK(reset_arms == arms, "the same absence asked twice");
	fini(&a, &b);

	departed(&a, &b, 1, false);
	a.sp.ctl_wedge = true;
	reset_run(&a.sp.ctl, 60000);
	CHECK(uevents == ev + 1 && strstr(uevent_last, "RDMANY_RESET_READING=departure") && lane_of(&a) &&
	      !a.sp.ctl.reset.run && !a.sp.stops_over_pending, "policy 1 at a departure: %s", uevent_last);
	fini(&a, &b);
}

/* ---- the attempt tells its lanes before the users' wait ------------------------------------------ */

#define TOLD_LINE(n) "rdmany_tb: soft0: auto reset of soft0: the links of " n " lanes of its positions end " \
	"for their owners (link_alive 0, reason RDMANY_TB_END_RESET), so that the processes that drive " \
	"them stop before the unbind; rings and paths stay as they are until then"
#define TOLD_ANY "lanes of its positions end for their owners (link_alive 0, reason RDMANY_TB_END_RESET)"

/* a lane's status page, the page its owner's process maps and polls: told by the reset */
static bool told(struct lcore_lane *ln)
{
	return !READ_ONCE(ln->status->link_alive) && ln->status->reason == RDMANY_TB_END_RESET;
}

/* ... alive, no end said */
static bool alive(struct lcore_lane *ln)
{
	return READ_ONCE(ln->status->link_alive) == 1 && !ln->status->reason;
}

/*
 * One process of the model: it holds the lanes in `held` (n of them; NULL: none any more) and one
 * of the contexts model_users counts at model_users_pos. It polls its lanes' status pages as the
 * engine does and, at the first link it finds ended, releases all its lanes and closes the device.
 * 1: it left.
 */
static unsigned int user_poll(struct lcore_lane **held, unsigned int n)
{
	bool ended = false;
	unsigned int i;

	for (i = 0; i < n; i++)
		if (held[i] && !READ_ONCE(held[i]->status->link_alive))
			ended = true;
	if (!ended)
		return 0;
	for (i = 0; i < n; i++) {
		if (held[i])
			lcore_release(held[i]);
		held[i] = NULL;
	}
	model_users--;
	return 1;
}

/*
 * Policy 2, the stuck verdict (the bench's trip on the software cable): before the users' wait, the
 * stuck controller's owned lane is told through its status page (link_alive 0, reason
 * RDMANY_TB_END_RESET), with one line, and nothing of it is deactivated; the other end's lane,
 * another controller's, is not told. Its process, which polls the page, leaves on it: the wait ends
 * at the next step, one poll later, and the unbind follows (on the bench it ran 28 s, until the
 * processes' own peer wait). A process that does not look still holds the attempt up for the 30 s
 * of the wait, and the attempt gives up with the lane told.
 */
static void t_reset_told(void)
{
	struct rdmany_tb_claim rq = { .ring_size = 64, .hop_out = 11, .hop_in = 11 };
	struct lcore_lane *held[1], *ln, *got;
	unsigned long stops;
	struct end a, b;
	unsigned int n;
	bool ad;
	u64 t;

	stuck_with(&a, &b, 2);
	model_users_pos = &a.sp.pos;
	model_users = 1;
	ln = held[0] = a.ln;
	stops = a.sp.stops_over_pending + a.sp.paths_off_over_pending;
	CHECK(alive(a.ln) && alive(b.ln), "the lanes are not alive before the attempt");
	CHECK(user_poll(held, 1) == 0 && model_users == 1, "the process left before the attempt");
	n = lcore_ctl_reset_step(&a.sp.ctl);
	CHECK(n == LCORE_RESET_POLL_MS && a.sp.ctl.reset.state == LCORE_RESET_USERS && a.sp.ctl.reset.run &&
	      !a.sp.unbinds, "not awaiting the users: %u, state %u", n, a.sp.ctl.reset.state);
	CHECK(told(ln), "the owned lane's status page: link_alive %u, reason %u", ln->status->link_alive,
	      ln->status->reason);
	CHECK(ln->state == RDMANY_TB_ST_HEARD && ln->rings_on && ln->paths_on && lcore_tx_pending(ln) == 1 &&
	      a.sp.stops_over_pending + a.sp.paths_off_over_pending == stops,
	      "the lane was deactivated: state %u, rings %d, paths %d", ln->state, ln->rings_on, ln->paths_on);
	CHECK(alive(b.ln), "the other end's lane, on another controller, was told");
	CHECK(said(TOLD_LINE("1"), 2) == 1 &&
	      strstr(kshim_last, "auto reset of soft0: 1 processes have its RDMA devices open; they are awaited"),
	      "the lines before the wait: %s", kshim_last);
	CHECK(user_poll(held, 1) == 1 && !model_users && !held[0], "the process did not leave on the word");
	a.ln = NULL;
	CHECK(ln->state == RDMANY_TB_ST_PARKED && ln->status->reason == RDMANY_TB_END_RESET && !ln->status->link_alive,
	      "the release did not keep the reset's reason: state %u, reason %u", ln->state, ln->status->reason);
	model_now += n;
	lcore_ctl_reset_step(&a.sp.ctl);
	CHECK(a.sp.unbinds == 1 && a.sp.resets == 1 && a.sp.binds == 1,
	      "the wait did not end at the next step: %lu unbinds", a.sp.unbinds);
	reset_run(&a.sp.ctl, 120000);
	CHECK(strstr(kshim_last, "its peer is back; the processes that used it (1 at most) had left at the lost link before the unbind"),
	      "the closing line: %s", kshim_last);
	model_users_pos = NULL;
	reset_fini(&a, &b);

	/* a process that does not look */
	stuck_with(&a, &b, 2);
	model_users_pos = &a.sp.pos;
	model_users = 1;
	t = reset_run(&a.sp.ctl, 60000);
	CHECK(!a.sp.unbinds && a.sp.ctl.reset.mark && t >= LCORE_RESET_USERS_MS - LCORE_RESET_POLL_MS &&
	      t <= LCORE_RESET_USERS_MS + 1000 && strstr(kshim_last, ") gave up: 1 processes still have its RDMA devices open after 30000 ms"),
	      "the wait's bound: %llu ms, %s", t, kshim_last);
	CHECK(told(a.ln) && a.ln->rings_on && lcore_claim(&a.sp.pos, &rq, &a, false, &got, &ad) == -ENETDOWN,
	      "after the give-up: the lane not told, or a claim taken");
	model_users = 0;
	model_users_pos = NULL;
	reset_fini(&a, &b);
}

/*
 * The lanes told by state, a reading on a healthy controller at policy 2: an owned lane in use and an
 * owned lane not started yet are told (the latter's START is then refused, its word staying 0); a
 * parked lane keeps the reason of its release, its paths and rings as they were. The process that
 * holds the two owned lanes leaves on the word.
 */
static void t_reset_told_states(void)
{
	struct rdmany_tb_claim rq = { .ring_size = 64, .hop_out = 11, .hop_in = 11 };
	struct lcore_lane *held[2], *lp, *ls, *l10;
	static int parker;
	struct end a, b;
	unsigned int n;
	bool ad;

	pair(&a, &b, true, false);
	a.sp.pos.auto_reset = 2;
	model_now = 1000;
	hello2(&a, &b);
	CHECK(open_hop(&a, &parker, 12, &lp, NULL) == 0, "the lane to park");
	lcore_release(lp);
	CHECK(lp->state == RDMANY_TB_ST_PARKED && lp->paths_on && !lp->status->link_alive &&
	      lp->status->reason == RDMANY_TB_END_RELEASE, "not parked: state %u", lp->state);
	CHECK(lcore_claim(&a.sp.pos, &rq, &a, false, &ls, &ad) == 0 && !ad && ls->state == RDMANY_TB_ST_SETUP &&
	      !ls->status->link_alive && !ls->status->reason, "the lane not started");
	l10 = held[0] = a.ln;
	held[1] = ls;
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's reading");
	model_users_pos = &a.sp.pos;
	model_users = 1;
	n = lcore_ctl_reset_step(&a.sp.ctl);
	CHECK(n == LCORE_RESET_POLL_MS && a.sp.ctl.reset.state == LCORE_RESET_USERS && !a.sp.unbinds,
	      "not awaiting the users: state %u", a.sp.ctl.reset.state);
	CHECK(told(l10) && l10->state == RDMANY_TB_ST_HEARD && l10->rings_on && l10->paths_on,
	      "the lane in use: link_alive %u, reason %u, state %u", l10->status->link_alive,
	      l10->status->reason, l10->state);
	CHECK(told(ls) && ls->state == RDMANY_TB_ST_SETUP, "the lane not started: reason %u", ls->status->reason);
	CHECK(lcore_start(ls) == -ENETDOWN && told(ls) && ls->state == RDMANY_TB_ST_SETUP && !ls->rings_on,
	      "the lane not started could start, or its word came back");
	CHECK(!lp->status->link_alive && lp->status->reason == RDMANY_TB_END_RELEASE &&
	      lp->state == RDMANY_TB_ST_PARKED && lp->rings_on && lp->paths_on,
	      "the parked lane: link_alive %u, reason %u, state %u", lp->status->link_alive,
	      lp->status->reason, lp->state);
	CHECK(alive(b.ln) && said(TOLD_LINE("2"), 2) == 1, "the other end's lane told, or the line: %s",
	      kshim_lines[(kshim_nlines - 2) % KSHIM_LINES]);
	CHECK(!a.sp.stops_over_pending && !a.sp.paths_off_over_pending, "something was deactivated");
	CHECK(user_poll(held, 2) == 1 && !model_users, "the process did not leave on the word");
	a.ln = NULL;
	model_now += n;
	lcore_ctl_reset_step(&a.sp.ctl);
	CHECK(a.sp.unbinds == 1, "the wait did not end at the next step");
	reset_run(&a.sp.ctl, 120000);
	model_users_pos = NULL;
	reset_fini(&a, &b);
}

/*
 * Lanes whose peer went: an owned one and a parked one with frames pending keep RDMANY_TB_END_PEER,
 * the parked one its rings and frames as they were; nothing else is told (0 lanes). The process that
 * holds the owned one had seen its link end already and leaves.
 */
static void t_reset_told_lost(void)
{
	struct lcore_lane *held[1], *l11, *lp;
	struct end a, b;
	unsigned int n;
	u32 k;

	pair(&a, &b, true, false);
	a.sp.pos.auto_reset = 2;
	model_now = 1000;
	hello2(&a, &b);
	CHECK(open_hop(&a, &a, 11, &l11, NULL) == 0, "a's second lane");
	for (k = 0; k < 3; k++)
		CHECK(send1(a.ln, 1 + k) == 0, "frame %u", k);
	soft_cable_set(&a.sp, false);
	CHECK(a.ln->lost && l11->lost && a.ln->status->reason == RDMANY_TB_END_PEER &&
	      l11->status->reason == RDMANY_TB_END_PEER, "the peer's departure was not said");
	lp = a.ln;
	lcore_release(a.ln);
	lcore_release(b.ln);
	a.ln = b.ln = NULL;
	CHECK(lp->state == RDMANY_TB_ST_PARKED && lp->lost && lcore_tx_pending(lp) == 3, "not parked lost");
	held[0] = l11;
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's reading");
	model_users_pos = &a.sp.pos;
	model_users = 1;
	n = lcore_ctl_reset_step(&a.sp.ctl);
	CHECK(n == LCORE_RESET_POLL_MS && a.sp.ctl.reset.state == LCORE_RESET_USERS, "not awaiting the users");
	CHECK(!l11->status->link_alive && l11->status->reason == RDMANY_TB_END_PEER,
	      "the owned lost lane: reason %u", l11->status->reason);
	CHECK(!lp->status->link_alive && lp->status->reason == RDMANY_TB_END_PEER && lp->rings_on &&
	      lcore_tx_pending(lp) == 3 && !a.sp.stops_over_pending,
	      "the parked lost lane: reason %u, pending %u", lp->status->reason, lcore_tx_pending(lp));
	CHECK(said(TOLD_LINE("0"), 2) == 1, "the line: %s", kshim_lines[(kshim_nlines - 2) % KSHIM_LINES]);
	CHECK(user_poll(held, 1) == 1 && !model_users, "the process did not leave");
	model_now += n;
	lcore_ctl_reset_step(&a.sp.ctl);
	CHECK(a.sp.unbinds == 1, "the wait did not end at the next step");
	reset_run(&a.sp.ctl, 120000);
	CHECK(strstr(kshim_last, "its peer is not back 30000 ms after the bind"), "the closing line: %s", kshim_last);
	model_users_pos = NULL;
	fini(&a, &b);
}

/*
 * a departure at a (policy 2, its control ring standing) and c, another position of a's host
 * interface at policy 2, whose lane, heard toward d, a process holds
 */
static void departed_other(struct end *a, struct end *b, struct end *c, struct end *d)
{
	pair(c, d, false, false);
	hello2(c, d);
	departed(a, b, 2, false);
	a->sp.ctl_wedge = true;
	lcore_pos_detach(&c->sp.pos);
	snprintf(c->sp.pos.where, sizeof(c->sp.pos.where), "soft2");
	c->sp.pos.auto_reset = 2;
	lcore_pos_attach(&c->sp.pos, &a->sp.ctl);
}

static void other_fini(struct end *a, struct end *b, struct end *c, struct end *d)
{
	if (c->ln)
		lcore_release(c->ln);
	lcore_release(d->ln);
	c->ln = d->ln = NULL;
	fini(c, d);
	fini(a, b);
}

/*
 * A departure: the lighter first step is unchanged and tells nothing (the other position's lane stays
 * alive while the host is awaited, and the host found again ends the attempt with it alive). When
 * the step goes on to the unbind, the lanes are told there, before the users' wait, and the process
 * that holds the other position's lane leaves on it.
 */
static void t_reset_told_light(void)
{
	struct end a, b, c, d;
	struct lcore_lane *held[1];
	unsigned int n, i;

	departed_other(&a, &b, &c, &d);
	kshim_watch = TOLD_ANY;
	kshim_watched = 0;
	n = lcore_ctl_reset_step(&a.sp.ctl);
	for (i = 0; i < 40 && a.sp.ctl.reset.state != LCORE_RESET_LIGHT; i++) {
		model_now += n;
		n = lcore_ctl_reset_step(&a.sp.ctl);
	}
	CHECK(a.sp.ctl.reset.state == LCORE_RESET_LIGHT && a.sp.ctl.reset.run && alive(c.ln) && !kshim_watched,
	      "the lighter first step told: state %u, link_alive %u, %u lines", a.sp.ctl.reset.state,
	      c.ln->status->link_alive, kshim_watched);
	model_now += 3000;
	soft_cable_set(&a.sp, true);
	n = lcore_ctl_reset_step(&a.sp.ctl);
	CHECK(!n && a.sp.ctl.reset.state == LCORE_RESET_IDLE && !a.sp.unbinds && alive(c.ln) && !kshim_watched &&
	      strstr(kshim_last, "and the host was found again 3000 ms later; no reset was needed"),
	      "the host found again: %u lines, link_alive %u: %s", kshim_watched, c.ln->status->link_alive,
	      kshim_last);
	other_fini(&a, &b, &c, &d);

	departed_other(&a, &b, &c, &d);
	model_users_pos = &c.sp.pos;
	model_users = 1;
	held[0] = c.ln;
	kshim_watched = 0;
	n = lcore_ctl_reset_step(&a.sp.ctl);
	for (i = 0; i < 80 && a.sp.ctl.reset.state != LCORE_RESET_USERS; i++) {
		CHECK(a.sp.ctl.reset.state != LCORE_RESET_LIGHT || alive(c.ln), "told while the host was awaited");
		model_now += n;
		n = lcore_ctl_reset_step(&a.sp.ctl);
	}
	CHECK(a.sp.ctl.reset.state == LCORE_RESET_USERS && told(c.ln) && kshim_watched == 1 && !a.sp.unbinds,
	      "not told on the way to the unbind: state %u, reason %u, %u lines", a.sp.ctl.reset.state,
	      c.ln->status->reason, kshim_watched);
	CHECK(said(TOLD_LINE("1"), 2) == 1 && c.ln->state == RDMANY_TB_ST_HEARD && c.ln->rings_on && c.ln->paths_on,
	      "the line, or the other position's lane deactivated");
	CHECK(user_poll(held, 1) == 1 && !model_users, "the process did not leave");
	c.ln = NULL;
	model_now += n;
	lcore_ctl_reset_step(&a.sp.ctl);
	CHECK(a.sp.unbinds == 1, "the wait did not end at the next step");
	reset_run(&a.sp.ctl, 120000);
	kshim_watch = NULL;
	model_users_pos = NULL;
	other_fini(&a, &b, &c, &d);
}

/*
 * Nothing is told where no attempt goes ahead: policies 0 (the verdict alone) and 1 (the request
 * alone), and every refusal: pinned pages under a descriptor, a function the back end may not reset,
 * a reading within the rate limit (which stops the controller) and the mark's. The process that
 * polls its lane's status page sees nothing and stays.
 */
static void t_reset_told_not(void)
{
	struct lcore_orphan o = { .release = orphan_release };
	struct lcore_lane *held[1];
	struct end a, b;
	u32 level;

	for (level = 0; level <= 1; level++) {
		stuck_with(&a, &b, level);
		reset_run(&a.sp.ctl, 60000);
		held[0] = a.ln;
		model_users_pos = &a.sp.pos;
		model_users = 1;
		CHECK(alive(a.ln) && user_poll(held, 1) == 0 && !a.sp.unbinds && !a.sp.ctl.reset.run,
		      "policy %u told the lane: link_alive %u, reason %u", level, a.ln->status->link_alive,
		      a.ln->status->reason);
		model_users = 0;
		model_users_pos = NULL;
		reset_fini(&a, &b);
	}

	pair(&a, &b, true, false);
	a.sp.pos.auto_reset = 2;
	model_now = 1000;
	fault_then_lanes(&a, &b, true, true);
	a.ln->mem_seen = true;
	CHECK(lcore_orphan_add(a.ln, &o), "the orphan was not kept");
	watch_run(&a, &b, 4 * lcore_stuck_ms, true);
	reset_run(&a.sp.ctl, 60000);
	CHECK(strstr(kshim_last, "auto reset of soft0 refused (its transmit side was judged stuck (lane ") &&
	      alive(a.ln) && !a.sp.unbinds, "the orphans' refusal told the lane: %s", kshim_last);
	reset_fini(&a, &b);

	stuck_with(&a, &b, 2);
	a.sp.reset_refuse = "its driver is none, not thunderbolt";
	reset_run(&a.sp.ctl, 60000);
	CHECK(strstr(kshim_last, "): its driver is none, not thunderbolt (-1)") && alive(a.ln) && !a.sp.unbinds,
	      "the back end's refusal told the lane: %s", kshim_last);
	a.sp.reset_refuse = NULL;
	reset_fini(&a, &b);

	stuck_with(&a, &b, 2);
	reset_run(&a.sp.ctl, 120000);
	CHECK(a.sp.unbinds == 1 && !a.sp.ctl.reset.mark, "the first reset did not run");
	lcore_release(a.ln);
	lcore_release(b.ln);
	a.ln = b.ln = NULL;
	spin(&a, &b, 3);
	hello2(&a, &b);
	kshim_watch = TOLD_ANY;
	kshim_watched = 0;
	model_now += 60000;
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's second reading");
	reset_run(&a.sp.ctl, 120000);
	CHECK(a.sp.unbinds == 1 && a.sp.ctl.reset.mark && alive(a.ln) &&
	      strstr(kshim_last, "auto reset of soft0 refused (a trial's second reading): its last reset began "),
	      "the rate limit's refusal told the lane: %s", kshim_last);
	ask_as(&a.sp.ctl, &a.sp.pos, LCORE_READ_STALL, "a trial's third reading");
	reset_run(&a.sp.ctl, 120000);
	/* refused for the mark, silently: the rate limit's line said it once */
	CHECK(a.sp.unbinds == 1 && alive(a.ln) && !kshim_watched && a.sp.ctl.reset.mark &&
	      a.sp.ctl.reset.state == LCORE_RESET_IDLE && !a.sp.ctl.reset.run,
	      "the mark's refusal told the lane: %u lines, state %u", kshim_watched, a.sp.ctl.reset.state);
	kshim_watch = NULL;
	reset_fini(&a, &b);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "-v"))
		kshim_quiet = 0;
	t_hello();
	t_nobody();
	t_stale();
	t_heard_at_enable();
	t_post_before_paths();
	t_owner_killed();
	t_model_trips();
	t_peer_killed(false);
	t_peer_killed(true);
	t_peer_host_gone();
	t_lost_back();
	t_lost_claim_first();
	t_lost_back_fails();
	t_lost_gone_drop();
	t_lost_gone_keep();
	t_lost_owned();
	t_lost_other_host_drop();
	t_lost_other_host_keep();
	t_lost_unknown_host();
	t_lost_no_revive();
	t_lost_drained_said();
	t_stuck_verdict();
	t_stuck_healthy();
	t_stuck_peer_silent();
	t_stuck_backlog();
	t_stuck_two_positions();
	t_stall_verdict();
	t_stall_peer_silent();
	t_stall_slow();
	t_stall_off();
	t_stall_kept_drained();
	t_parked_left();
	t_restart_off();
	t_restart_on();
	t_restart_not();
	t_restart_fails();
	t_restart_policy();
	t_peer_said();
	t_peer_keeps();
	t_peer_keeps_cleared();
	t_restart_uncounted();
	t_keep_one();
	t_keep_one_peer_keeps();
	t_keep_one_pending();
	t_keep_one_unchanged();
	t_keep_one_policy();
	t_keep_one_next();
	t_keep_one_lost();
	t_orphans();
	t_orphan_outlives_device();
	t_destroy();
	t_two_lanes();
	t_keep_paths_set();
	t_posted_adopted();
	t_limits();
	t_reset_off();
	t_reset_ask();
	t_reset_run();
	t_reset_users();
	t_reset_orphans();
	t_reset_rate();
	t_reset_once();
	t_reset_not_ours();
	t_reset_stall();
	t_reset_revived();
	t_reset_keep_one();
	t_reset_departure();
	t_reset_told();
	t_reset_told_states();
	t_reset_told_lost();
	t_reset_told_light();
	t_reset_told_not();
	printf("link core model: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
