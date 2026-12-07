// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * test_uclink.c - the frame link over unreliable connected queue pairs (src/tblink_uc.c) on the simulated device
 * (src/ucdev_sim.c), driven as the cable back end drives a link, with no back end above it: what the link itself
 * promises (frames in order with their lengths, readable for its window, nothing before both ends are armed, one
 * queue pair per restart of the other end) and what it does with the device's rules (a sender that outruns its
 * receiver, an address that does not resolve, a peer set to another link, a record left by a process that is gone,
 * a lane held by another).
 *
 * The link's source is included, so that the test reads its state (generation, armed, the counts).
 *
 *   test_uclink [directory]     the simulation's directory (default: one made under RDMANY_TEST_DIR, /dev/shm or /tmp)
 *   RDMANY_UC_MEET=udp:=::1    the meeting by datagrams, over the loopback address: the tests that hold for it
 *   UCLINK_REAL=<spec>,<spec>   the two ends of a real cable on one host, over the verbs device (a Mac cabled to
 *                               itself: "rdma_en1:1:7:loop,rdma_en2:2:7:loop"): order, outrun and restart, with the
 *                               times a real device takes
 */
#include "../../../phy/uc/link_uc.c"

#include <sys/wait.h>

static int g_fail;
static char g_dir[200];

#define CHECK(cond, ...) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "  FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
			fprintf(stderr, __VA_ARGS__); \
			fprintf(stderr, "\n"); \
			g_fail++; \
			return; \
		} \
	} while (0)

/* The two ends of the cable under test: the simulated device's ports 24 and 28, or with UCLINK_REAL=<spec>,<spec>
 * the two ends of a real cable on one host (specs of rdmany_link_uc: "rdma_en1:1:7:loop,rdma_en2:2:7:loop"), for the tests
 * that need no simulation: order, outrun, restart. */
static const struct rdmany_link_ops *g_ops = &rdmany_link_uc_sim;
static char g_sa[RDMANY_SPEC_MAX] = "24", g_sb[RDMANY_SPEC_MAX] = "28";
static int g_real;

static int open_a(struct rdmany_link_end **l)
{
	return g_ops->open(g_sa, l);
}

static int open_b(struct rdmany_link_end **l)
{
	return g_ops->open(g_sb, l);
}

static void sim_env_set(const char *ports)
{
	char env[300];

	snprintf(env, sizeof(env), "%s:%s", g_dir, ports);
	setenv("RDMANY_SIM", env, 1);
	setenv("RDMANY_SIM_GROUP", "24,28", 1);
}

static void clean_dir(void)
{
	char cmd[300];

	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_dir);
	if (system(cmd))
		perror("rm");
	mkdir(g_dir, 0700);
}

/* Let both ends look at each other until both are armed, or ms milliseconds passed. */
static int arm(struct rdmany_link_end *a, struct rdmany_link_end *b, unsigned ms)
{
	uint64_t until = tbu_now() + (uint64_t)ms * 1000000ull;
	const uint8_t *data;
	uint32_t len;

	while (tbu_now() < until) {
		if (a && ((struct tbu *)a)->armed && (!b || ((struct tbu *)b)->armed))
			return 1;
		/* nothing is in flight in these tests while an end is unarmed: a frame here would be a fault */
		if (a && a->ops->rx_next(a, &data, &len) != 0 && !((struct tbu *)a)->broken)
			return -1;
		if (b && b->ops->rx_next(b, &data, &len) != 0 && !((struct tbu *)b)->broken)
			return -1;
		if ((a && ((struct tbu *)a)->broken) || (b && ((struct tbu *)b)->broken))
			return 0;
		usleep(100);
	}
	return a && ((struct tbu *)a)->armed && (!b || ((struct tbu *)b)->armed);
}

/* Let the ends look for ms milliseconds, whatever their state; 1 when `a` is armed after it. */
static int quiet(struct rdmany_link_end *a, unsigned ms)
{
	uint64_t until = tbu_now() + (uint64_t)ms * 1000000ull;
	const uint8_t *data;
	uint32_t len;

	while (tbu_now() < until) {
		if (a->ops->rx_next(a, &data, &len) != 0)
			break;
		usleep(100);
	}
	return ((struct tbu *)a)->armed;
}

static uint32_t g_len[65536];           /* the length each frame of a stream was sent with */

static void fill(uint8_t *p, uint32_t len, uint64_t seq)
{
	for (uint32_t i = 0; i < len; i++)
		p[i] = (uint8_t)(seq * 131 + i * 7 + (seq >> 8));
}

static int same(const uint8_t *p, uint32_t len, uint64_t seq)
{
	for (uint32_t i = 0; i < len; i++)
		if (p[i] != (uint8_t)(seq * 131 + i * 7 + (seq >> 8)))
			return 0;
	return 1;
}

static uint32_t len_of(uint64_t seq)
{
	static const uint32_t lens[] = { 16, 4096, 48, 4096, 4096, 1024, 4080, 4096 };

	return lens[seq % 8];
}

/* n frames from x to y, in bursts and by copy, the receiver taking them as they come and checking each; frames
 * handed out are checked again `rx_window - 1` frames later, where they must still be readable. */
static void stream(struct rdmany_link_end *x, struct rdmany_link_end *y, uint64_t n, uint64_t first)
{
	static const uint8_t *kept[TBU_RX_SLOTS];
	static uint32_t kept_len[TBU_RX_SLOTS];
	uint64_t sent = first, got = first, until = tbu_now() + 20000000000ull;
	uint8_t frame[RDMANY_LINK_FRAME];

	memset(kept, 0, sizeof(kept));
	while (got < first + n) {
		const uint8_t *data;
		uint32_t len;
		int rc;

		CHECK(tbu_now() < until, "stalled: %llu sent, %llu received of %llu", (unsigned long long)(sent - first),
		      (unsigned long long)(got - first), (unsigned long long)n);
		/* the back end's window: never more than rx_window frames the receiver has not taken */
		if (sent < first + n && sent - got < y->rx_window - TBU_BURST_FRAMES) {
			if (sent % 5 == 0) {
				fill(frame, len_of(sent), sent);
				rc = x->ops->tx_ctl(x, frame, len_of(sent));
				CHECK(rc == 0 || rc == -EAGAIN, "tx_ctl: %d", rc);
				if (!rc) {
					g_len[sent & 0xFFFF] = len_of(sent);
					sent++;
				}
			} else {
				size_t cap = 0, off = 0;
				uint8_t *b = x->ops->tx_get(x, &cap);
				uint64_t k = 0, want = 1 + sent % 7;

				if (b) {
					CHECK(cap >= RDMANY_LINK_BURST_MIN && cap <= RDMANY_LINK_BURST_MAX, "tx_get gave %zu bytes", cap);
					/* a burst: whole frames, the last one shorter */
					while (k < want && sent + k < first + n && off + RDMANY_LINK_FRAME <= cap) {
						uint32_t l = k + 1 == want || sent + k + 1 == first + n ? (uint32_t)(16 + 16 * ((sent + k) % 200)) : RDMANY_LINK_FRAME;

						fill(b + off, l, sent + k);
						g_len[(sent + k) & 0xFFFF] = l;
						off += l;
						k++;
						if (l != RDMANY_LINK_FRAME)
							break;
					}
					rc = x->ops->tx_put(x, b, off);
					CHECK(rc == 0, "tx_put of %zu bytes: %d", off, rc);
					sent += k;
				}
			}
		}
		rc = y->ops->rx_next(y, &data, &len);
		CHECK(rc >= 0, "rx_next: %d", rc);
		if (rc == 1) {
			CHECK(len == g_len[got & 0xFFFF], "frame %llu arrived with %u bytes, sent with %u", (unsigned long long)got, len, g_len[got & 0xFFFF]);
			CHECK(same(data, len, got), "frame %llu arrived wrong (%u bytes)", (unsigned long long)got, len);
			/* the frame handed out rx_window - 1 frames ago is still what it was */
			if (got - first >= y->rx_window - 1) {
				uint64_t old = got - (y->rx_window - 1);

				CHECK(same(kept[old % TBU_RX_SLOTS], kept_len[old % TBU_RX_SLOTS], old), "frame %llu was overwritten %u frames after it was handed out",
				      (unsigned long long)old, y->rx_window - 1);
			}
			kept[got % TBU_RX_SLOTS] = data;
			kept_len[got % TBU_RX_SLOTS] = len;
			got++;
		}
		/* the sender's own receive side is polled too, as a back end does */
		rc = x->ops->rx_next(x, &data, &len);
		CHECK(rc == 0, "the sender received a frame nobody sent (%d)", rc);
	}
}

static void t_order(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	uint8_t one[64] = { 1 };
	size_t cap;

	clean_dir();
	sim_env_set("24,28");
	uint64_t t0;

	CHECK(open_a(&a) == 0, "open the first end");
	/* alone, an end is not armed and sends nothing */
	CHECK(quiet(a, 20) == 0, "an end alone is armed");
	CHECK(a->ops->tx_ctl(a, one, sizeof(one)) == -EAGAIN, "a frame left with no peer");
	CHECK(a->ops->tx_get(a, &cap) == NULL, "a burst was offered with no peer");
	CHECK(open_b(&b) == 0, "open the second end");
	CHECK(a->port != a->peer_port && a->peer_port == b->port && b->peer_port == a->port && a->cable_id == b->cable_id, "the ends' numbers");
	t0 = tbu_now();
	CHECK(arm(a, b, 5000) == 1, "the two ends did not arm");
	if (g_real)
		printf("uclink   the two ends armed %.1f ms after the second was opened\n", (tbu_now() - t0) / 1e6);
	CHECK(((struct tbu *)a)->gen == 1 && ((struct tbu *)b)->gen == 1, "a first meeting cost more than one queue pair an end (%u, %u)",
	      ((struct tbu *)a)->gen, ((struct tbu *)b)->gen);
	stream(a, b, 20000, 0);
	if (!g_fail)
		stream(b, a, 20000, 0);
	a->ops->close(a);
	b->ops->close(b);
}

/* A sender that outruns its receiver: with a device that holds a sender back, the link refuses more at some point
 * and loses nothing. (Without such a device it is the back end's window that keeps a sender in.) */
static void t_outrun(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	uint8_t frame[RDMANY_LINK_FRAME];
	const uint8_t *data;
	uint64_t sent = 0, got = 0;
	uint32_t len;
	int rc = 0;

	clean_dir();
	sim_env_set("24,28");
	CHECK(open_a(&a) == 0 && open_b(&b) == 0, "open");
	CHECK(arm(a, b, 5000) == 1, "arm");
	if (!(((struct tbu *)a)->info.caps & UCDEV_CAP_HWFC)) {
		/* a device that drops what finds no receive: there it is the back end's window that keeps a sender in */
		printf("uclink   outrun: not for a device that holds no sender back\n");
		a->ops->close(a);
		b->ops->close(b);
		return;
	}
	while (sent < 4 * TBU_RX_SLOTS) {
		fill(frame, RDMANY_LINK_FRAME, sent);
		rc = a->ops->tx_ctl(a, frame, RDMANY_LINK_FRAME);
		if (rc)
			break;
		sent++;
	}
	CHECK(rc == -EAGAIN, "the link took %llu frames from a sender whose receiver takes none (%d)", (unsigned long long)sent, rc);
	CHECK(sent >= TBU_RX_SLOTS - TBU_WINDOW && sent <= TBU_RX_SLOTS - TBU_WINDOW + TBU_CTL, "the link took %llu frames, the receiver had %u receives posted",
	      (unsigned long long)sent, TBU_RX_SLOTS - TBU_WINDOW);
	/* the receiver wakes: everything arrives, in order, and the sender goes on */
	for (uint64_t until = tbu_now() + 10000000000ull; got < 2000 && tbu_now() < until;) {
		if (sent < 2000) {
			fill(frame, RDMANY_LINK_FRAME, sent);
			if (!a->ops->tx_ctl(a, frame, RDMANY_LINK_FRAME))
				sent++;
		}
		rc = b->ops->rx_next(b, &data, &len);
		CHECK(rc >= 0, "rx_next: %d", rc);
		if (rc == 1) {
			CHECK(len == RDMANY_LINK_FRAME && same(data, len, got), "frame %llu arrived wrong", (unsigned long long)got);
			got++;
		}
		/* the sender's end is polled as a back end polls it (the simulated device moves what waited in it only
		 * when its owner calls; a real one needs no call) */
		CHECK(a->ops->rx_next(a, &data, &len) == 0, "the sender received a frame nobody sent");
	}
	CHECK(got == 2000, "%llu frames of 2000 arrived", (unsigned long long)got);
	a->ops->close(a);
	b->ops->close(b);
}

/* The other end closes and comes anew, twice: each time this end makes one queue pair and no more, and frames
 * flow again. */
static void t_restart(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	struct tbu *ua;

	clean_dir();
	sim_env_set("24,28");
	CHECK(open_a(&a) == 0 && open_b(&b) == 0, "open");
	ua = (struct tbu *)a;
	CHECK(arm(a, b, 5000) == 1, "arm");
	stream(a, b, 300, 0);
	for (int round = 1; round <= (g_real ? 4 : 2) && !g_fail; round++) {
		uint32_t gen = ua->gen;
		uint64_t session = ((struct tbu *)b)->session, t0;

		t0 = tbu_now();
		b->ops->close(b);
		b = NULL;
		if (g_real)
			printf("uclink   round %d: the close of an end took %.1f ms\n", round, (tbu_now() - t0) / 1e6);
		/* by datagrams with no key the far end's goodbye is believed only once the pair has been silent for the
		 * pending time (a datagram alone unarms nothing) */
		CHECK(quiet(a, ua->sock >= 0 && !ua->mkey ? 150 + (unsigned)(ua->pend_ns / 1000000ull) : 150) == 0, "round %d: armed with no peer",
		      round);
		CHECK(ua->gen == gen, "round %d: a queue pair was made while the peer was only gone", round);
		t0 = tbu_now();
		CHECK(open_b(&b) == 0, "round %d: open again", round);
		CHECK(((struct tbu *)b)->session != session, "round %d: the same session twice", round);
		CHECK(arm(a, b, 30000) == 1, "round %d: the ends did not arm again", round);
		if (g_real) {
			/* a real device may refuse a connect made just after a queue pair went: the link tries again with
			 * another, so the count is said and not held to one */
			printf("uclink   round %d: armed again %.1f ms after the new end's open; queue pairs made: %u by the surviving end, %u by the new one\n", round,
			       (tbu_now() - t0) / 1e6, ua->gen - gen, ((struct tbu *)b)->gen);
		} else {
			CHECK(ua->gen == gen + 1, "round %d: the surviving end made %u queue pairs for one restart of its peer", round, ua->gen - gen);
			CHECK(((struct tbu *)b)->gen == 1, "round %d: the new end made %u queue pairs", round, ((struct tbu *)b)->gen);
		}
		/* the survivor's frame numbers go on (its slots too); the new end's start anew */
		stream(b, a, 700, 0);
		if (!g_fail)
			stream(a, b, 700, 0);
	}
	if (a)
		a->ops->close(a);
	if (b)
		b->ops->close(b);
}

/* A record written by hand at the peer's place: one that end `u` may believe (signed with u's key where it has one,
 * naming u's session as read, newer than the last), unless `plain` asks for one with no tag at all. */
static uint64_t g_forge_seq;
static void forge_as(struct tbu *u, uint32_t link, uint32_t pid, int with_addr, uint64_t session, int plain);
static void forge(struct tbu *u, uint32_t link, uint32_t pid, int with_addr)
{
	forge_as(u, link, pid, with_addr, 0x1122334455667788ull, 0);
}

static void forge_as(struct tbu *u, uint32_t link, uint32_t pid, int with_addr, uint64_t session, int plain)
{
	struct tbu_rec r;
	int fd;

	memset(&r, 0, sizeof(r));
	r.magic = TBU_MAGIC;
	r.version = TBU_VERSION;
	r.link = link;
	r.pid = pid;
	r.session = session;
	r.gen = 1;
	r.seq = ++g_forge_seq;
	r.heard_session = u->session;
	r.epoch = u->held_epoch + 1;
	r.addr.qpn = 0x900;
	/* the LID the peer's simulated device would say: its port's number, or the one every device is told to say
	 * (RDMANY_UCSIM_LID) */
	r.addr.lid = getenv("RDMANY_UCSIM_LID") && *getenv("RDMANY_UCSIM_LID") ? (uint32_t)strtoul(getenv("RDMANY_UCSIM_LID"), NULL, 0) :
		     u->l.peer_port;
	if (with_addr) {
		/* the table's first entry only: an address the device resolves to nothing */
		r.addr.ngid = 1;
		r.addr.gid[0][0] = 0xfe;
		r.addr.gid[0][1] = 0x80;
		r.addr.gid[0][11] = 0xff;
		r.addr.gid[0][12] = 0xfe;
		r.addr.gid[0][15] = (uint8_t)u->l.peer_port;
	}
	if (u->mkey && !plain) {
		r.flags |= TBU_F_KEYED;
		tbu_rec_sign(u, &r, u->l.peer_port, 0, r.tag);
	}
	fd = open(u->peer_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0) {
		if (write(fd, &r, sizeof(r)) != (ssize_t)sizeof(r))
			perror("write");
		close(fd);
	}
}

/* The record now at an end's own place, and one put back there. */
static int rec_get(const char *path, struct tbu_rec *r)
{
	int fd = open(path, O_RDONLY), ok;

	if (fd < 0)
		return 0;
	ok = read(fd, r, sizeof(*r)) == (ssize_t)sizeof(*r);
	close(fd);
	return ok;
}

static void rec_put(const char *path, const struct tbu_rec *r)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);

	if (fd >= 0) {
		if (write(fd, r, sizeof(*r)) != (ssize_t)sizeof(*r))
			perror("write");
		close(fd);
	}
}

/* The meeting's key (by files; the datagram form of the whole test runs with a key through the suite). Two ends
 * with the same key arm and carry frames. An end with a key takes no record without a tag, none signed with another
 * key, and none a holder of the key wrote before this end's open (it cannot name this end's session); an end
 * without a key takes none that carries a tag. An older record of the session held changes nothing. */
static void t_keyed(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	struct tbu_rec old, kept;
	struct tbu *ua, *ub;
	/* the keys this run was started with, put back at the end */
	char *was_meet = getenv("RDMANY_UC_MEET_KEY") ? strdup(getenv("RDMANY_UC_MEET_KEY")) : NULL;
	char *was_job = getenv("RDMANY_JOB_KEY") ? strdup(getenv("RDMANY_JOB_KEY")) : NULL;

	unsetenv("RDMANY_JOB_KEY");
	clean_dir();
	sim_env_set("24,28");
	setenv("RDMANY_UC_MEET_KEY", "the first key", 1);
	CHECK(open_a(&a) == 0 && open_b(&b) == 0 && arm(a, b, 5000) == 1, "two ends with the same key did not arm");
	ua = (struct tbu *)a;
	ub = (struct tbu *)b;
	CHECK(ua->mkey && (ua->peer_rec.flags & TBU_F_KEYED), "the record held carries no tag");
	stream(a, b, 300, 0);
	stream(b, a, 300, 0);
	/* what a holder of the key wrote in this meeting, kept for later */
	CHECK(rec_get(ub->mine_path, &kept), "the far end's record could not be read");
	/* an older record of the session held: nothing changes */
	old = kept;
	old.seq = 1;
	tbu_rec_sign(ub, &old, ub->l.port, 0, old.tag);
	rec_put(ub->mine_path, &old);
	CHECK(quiet(a, 300) == 1 && ua->conn_session == kept.session, "an older record of the session held unarmed the link");
	rec_put(ub->mine_path, &kept);
	stream(a, b, 200, 300);
	a->ops->close(a);
	b->ops->close(b);

	/* a new open of this end: the record kept from before is signed with the right key, and names another session */
	a = NULL;
	clean_dir();
	CHECK(open_a(&a) == 0, "open");
	ua = (struct tbu *)a;
	rec_put(ua->peer_path, &kept);
	CHECK(quiet(a, 300) == 0 && !ua->conn_session && !ua->peer_have, "a record from before this end's open was taken for its peer");
	CHECK(!ua->key_said, "a record signed with this end's key was called unsigned");
	/* a record with no tag, then one signed with another key */
	forge_as(ua, TBU_LINK_UC, (uint32_t)getpid(), 1, 0x2233445566778899ull, 1);
	CHECK(quiet(a, 300) == 0 && !ua->conn_session && !ua->peer_have && ua->key_said, "a record with no tag was taken by an end with a key");
	{
		char *mine = ua->mkey;
		size_t len = ua->mkey_len;

		ua->mkey = "another key";
		ua->mkey_len = 11;
		forge_as(ua, TBU_LINK_UC, (uint32_t)getpid(), 1, 0x33445566778899aaull, 0);
		ua->mkey = mine;
		ua->mkey_len = len;
	}
	CHECK(quiet(a, 300) == 0 && !ua->conn_session && !ua->peer_have, "a record signed with another key was taken");
	/* the other choice, unsigned: an end with a key does not end for it */
	forge_as(ua, TBU_LINK_RINGS, (uint32_t)getpid(), 1, 0x445566778899aabbull, 1);
	CHECK(quiet(a, 200) == 0 && !ua->broken, "an unsigned word ended an end that has a key");
	unlink(ua->peer_path);
	/* the far end comes with another key: they never meet; with the same key: they do */
	setenv("RDMANY_UC_MEET_KEY", "the second key", 1);
	b = NULL;
	CHECK(open_b(&b) == 0, "open b");
	CHECK(arm(a, b, 400) == 0, "two ends with different keys armed");
	b->ops->close(b);
	unsetenv("RDMANY_UC_MEET_KEY");
	b = NULL;
	CHECK(open_b(&b) == 0, "open b");
	ub = (struct tbu *)b;
	CHECK(arm(a, b, 400) == 0 && ub->key_said, "an end with no key met one with a key, or did not say why not");
	b->ops->close(b);
	setenv("RDMANY_UC_MEET_KEY", "the first key", 1);
	b = NULL;
	CHECK(open_b(&b) == 0, "open b");
	CHECK(arm(a, b, 5000) == 1, "the ends did not arm once both had the same key");
	stream(a, b, 300, 0);
	a->ops->close(a);
	b->ops->close(b);
	unsetenv("RDMANY_UC_MEET_KEY");
	/* the job's key stands for the meeting's when that is not set */
	setenv("RDMANY_JOB_KEY", "a job", 1);
	a = b = NULL;
	clean_dir();
	CHECK(open_a(&a) == 0 && open_b(&b) == 0 && arm(a, b, 5000) == 1, "two ends of one job did not arm");
	CHECK(((struct tbu *)a)->mkey && !strcmp(((struct tbu *)a)->mkey, "a job"), "the job's key is not the meeting's");
	a->ops->close(a);
	b->ops->close(b);
	unsetenv("RDMANY_JOB_KEY");
	if (was_meet)
		setenv("RDMANY_UC_MEET_KEY", was_meet, 1);
	if (was_job)
		setenv("RDMANY_JOB_KEY", was_job, 1);
	free(was_meet);
	free(was_job);
}

/* A peer whose address the device does not resolve, then one it refuses outright: the connect fails, the link says
 * so once, waits, and arms when a real peer comes. */
static void t_no_route(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	struct tbu *ua;

	clean_dir();
	sim_env_set("24,28");
	setenv("RDMANY_UCSIM_RESOLVE_MS", "20", 1);
	CHECK(rdmany_link_uc_sim.open("24", &a) == 0, "open");
	ua = (struct tbu *)a;
	if (ua->sock < 0 && ua->peer_addr == TBU_ADDR_AUTO) {
		/* Both ends on one host (the meeting by files): the queue pair is given the peer's number with this end's
		 * own address, which resolves by itself. A peer's address that does not resolve is then no obstacle: no
		 * time-out of the device's resolution is met. (The rest of this scenario is the other form, the peer's
		 * own address, as between two hosts.) */
		forge(ua, TBU_LINK_UC, (uint32_t)getpid(), 1);
		CHECK(quiet(a, 300) == 0, "armed toward a record that says it is connected to nothing");
		CHECK(ua->said != -ETIMEDOUT && ua->said != -EINVAL, "by files, with this end's own address, the connect answered %d: the "
		      "peer's address was asked for", ua->said);
		a->ops->close(a);
		clean_dir();
		CHECK(rdmany_link_uc_sim.open("24", &a) == 0, "open again");
		ua = (struct tbu *)a;
	}
	ua->peer_addr = TBU_ADDR_PEER;
	forge(ua, TBU_LINK_UC, (uint32_t)getpid(), 1);
	CHECK(quiet(a, 300) == 0, "armed toward an address that does not resolve");
	CHECK(ua->said == -ETIMEDOUT, "the connect answered %d, not a time-out", ua->said);
	CHECK(!ua->broken, "a connect that timed out ended the link");
	forge(ua, TBU_LINK_UC, (uint32_t)getpid(), 0);
	CHECK(quiet(a, 1200) == 0, "armed toward a peer with no address");
	CHECK(ua->said == -EINVAL, "the connect answered %d, not a refusal", ua->said);
	unlink(ua->peer_path);
	CHECK(rdmany_link_uc_sim.open("28", &b) == 0, "open 28");
	CHECK(arm(a, b, 8000) == 1, "the ends did not arm after the failed connects");
	stream(a, b, 500, 0);
	a->ops->close(a);
	b->ops->close(b);
	unsetenv("RDMANY_UCSIM_RESOLVE_MS");
}

/* The far end says it runs the cable over another link: this end says both choices and stays unarmed. A record
 * whose writer is gone is no peer. A lane held is refused. An interface that is down is said at the open. */
static void t_refusals(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL, *c = NULL;
	const uint8_t *data;
	struct tbu *ua;
	uint32_t len;
	pid_t child;
	int status;

	clean_dir();
	sim_env_set("24,28");
	CHECK(rdmany_link_uc_sim.open("24", &a) == 0, "open");
	ua = (struct tbu *)a;
	CHECK(rdmany_link_uc_sim.open("24", &c) == -EBUSY, "a lane held by a link was opened again");
	CHECK(rdmany_link_uc_sim.open("24@7", &c) == 0, "another lane of the cable was refused");
	c->ops->close(c);
	/* a record whose writer is gone */
	child = fork();
	if (child == 0)
		_exit(0);
	waitpid(child, &status, 0);
	forge(ua, TBU_LINK_UC, (uint32_t)child, 1);
	CHECK(quiet(a, 100) == 0 && !ua->conn_session && ua->gen == 1 && !ua->said, "a record left by a process that is gone was taken for a peer");
	/* the other choice: said, and not armed; the link does not end for a record */
	forge(ua, 1, (uint32_t)getpid(), 1);
	quiet(a, 100);
	CHECK(ua->other_said && !ua->armed && !ua->conn_session, "an end set to another link was not refused");
	CHECK(!ua->broken && a->ops->rx_next(a, &data, &len) == 0, "a record ended the link");
	a->ops->close(a);
	/* an interface down: the device is listed and active, and the open says what is missing */
	setenv("RDMANY_UCSIM_IFDOWN", "28", 1);
	CHECK(rdmany_link_uc_sim.open("28", &b) == -ENETDOWN, "a device with no address was opened");
	unsetenv("RDMANY_UCSIM_IFDOWN");
}

/* Frames sent straight from caller memory: a region registered with the link, its frames handed over in place, the
 * word that they left, and what the link refuses to register. */
static void t_raw(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	size_t len = 96 * RDMANY_LINK_FRAME, sent = 0;
	uint8_t *mem = NULL;
	const uint8_t *data;
	uint64_t mark = 0, got = 0, until;
	uint32_t l;
	ssize_t q;
	int rc;

	clean_dir();
	sim_env_set("24,28");
	CHECK(posix_memalign((void **)&mem, RDMANY_LINK_PAGE, len + RDMANY_LINK_PAGE) == 0, "memory");
	for (size_t i = 0; i < len; i++)
		mem[i] = (uint8_t)(i * 13 + (i >> 12));
	CHECK(open_a(&a) == 0 && open_b(&b) == 0 && arm(a, b, 5000) == 1, "open and arm");
	if (((struct tbu *)a)->info.caps & UCDEV_CAP_REG_FIRST) {
		/* a device whose queue pairs use only what was registered before them: no zero copy is offered */
		CHECK(!(a->caps & RDMANY_LINK_CAP_RAW) && a->ops->mem_reg(a, 0, mem, len) == -ENOTSUP, "zero copy was offered over a device that takes no region on the way");
		printf("uclink   raw: not over a device whose queue pairs use only the regions registered before them\n");
		a->ops->close(a);
		b->ops->close(b);
		free(mem);
		return;
	}
	CHECK(a->caps & RDMANY_LINK_CAP_RAW, "the link does not say it sends from caller memory");
	CHECK(a->ops->tx_raw(a, mem, RDMANY_LINK_FRAME, &mark) == -ENOENT, "frames were taken from memory never registered");
	CHECK(a->ops->mem_reg(a, 1, mem, len) == -ENOTSUP, "a place to receive into was registered");
	CHECK(a->ops->mem_reg(a, 0, mem + 1, len) == -EINVAL, "memory off a page was registered");
	CHECK(a->ops->mem_reg(a, 0, mem, len) == 0, "mem_reg");
	CHECK(a->ops->mem_reg(a, 0, mem + RDMANY_LINK_PAGE, RDMANY_LINK_PAGE) == 0, "a part of a registered region is a second use of it");
	/* the whole region less a few bytes: whole frames, the last one shorter; the receiver takes them as they come */
	len -= 100;
	until = tbu_now() + 10000000000ull;
	while ((sent < len || got * RDMANY_LINK_FRAME < len) && tbu_now() < until) {
		if (sent < len) {
			q = a->ops->tx_raw(a, mem + sent, len - sent, &mark);
			CHECK(q >= 0 && (q % RDMANY_LINK_FRAME == 0 || sent + (size_t)q == len), "tx_raw gave %zd", q);
			sent += (size_t)q;
		}
		rc = b->ops->rx_next(b, &data, &l);
		CHECK(rc >= 0, "rx_next: %d", rc);
		if (rc == 1) {
			size_t off = (size_t)got * RDMANY_LINK_FRAME;

			CHECK(l == (len - off < RDMANY_LINK_FRAME ? len - off : RDMANY_LINK_FRAME) && !memcmp(data, mem + off, l), "frame %llu of the region arrived wrong (%u bytes)",
			      (unsigned long long)got, l);
			got++;
		}
		CHECK(a->ops->rx_next(a, &data, &l) == 0, "the sender received a frame");
	}
	CHECK(sent == len && got == (len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME, "%zu bytes sent of %zu, %llu frames arrived", sent, len, (unsigned long long)got);
	for (until = tbu_now() + 2000000000ull; (rc = a->ops->tx_done(a, mark)) == 0 && tbu_now() < until;)
		;
	CHECK(rc == 1, "the frames are not said to have left (%d)", rc);
	CHECK(a->ops->mem_unreg(a, 0, mem + RDMANY_LINK_PAGE, RDMANY_LINK_PAGE) == 0 && a->ops->mem_unreg(a, 0, mem, len + 100) == 0, "mem_unreg");
	CHECK(a->ops->mem_unreg(a, 0, mem, len + 100) == -ENOENT, "a region given back twice");
	CHECK(a->ops->tx_raw(a, mem, RDMANY_LINK_FRAME, &mark) == -ENOENT, "frames were taken from a region given back");
	/* what the device does not take as one region is refused, and the store is then copied by the back end */
	CHECK(a->ops->mem_reg(a, 0, mem, (size_t)1 << 30) == -E2BIG, "a region of 1 GiB was registered with a device that takes 16 MB");
	a->ops->close(a);
	b->ops->close(b);
	free(mem);
}

/* Two ends set to different links. An end on the rings that says so: the end on this link says the line that names
 * both, stays unarmed without ending, and the end on the rings hears it and says the same; a far end on this link
 * that comes after is met. An end that says nothing at all: this link says once that the far end may be absent or
 * set differently, does not end, and meets a peer that comes later. */
static void t_other(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	struct tbu_other *o = NULL;
	struct tbu *ua;
	const char *meet = getenv("RDMANY_UC_MEET");
	const uint8_t *data;
	uint32_t len;
	int heard = 0;

	clean_dir();
	sim_env_set("24,28");
	/* the silent end first */
	setenv("RDMANY_UC_SILENCE_MS", "100", 1);
	CHECK(open_a(&a) == 0, "open");
	ua = (struct tbu *)a;
	CHECK(quiet(a, 60) == 0 && !ua->silence_said, "the silence was said before its time");
	CHECK(quiet(a, 250) == 0 && ua->silence_said == 1 && !ua->broken, "silence for 300 ms: said %d, ended %d", ua->silence_said, ua->broken);
	CHECK(open_b(&b) == 0 && arm(a, b, 5000) == 1, "a peer that came after the silence was not met");
	CHECK(!ua->silence_said, "the silence stays said with a peer there");
	b->ops->close(b);
	a->ops->close(a);
	unsetenv("RDMANY_UC_SILENCE_MS");
	/* the end on the rings: the same cable (the simulation's key), its end 28 */
	CHECK(open_a(&a) == 0, "open again");
	ua = (struct tbu *)a;
	CHECK(rdmany_link_uc_other_open("sim:0000000024|0000000028", 28, 24, meet && !strncmp(meet, "udp:", 4) ? meet : g_dir, NULL, "28 (rings)", &o) == 0,
	      "the end on the rings could not speak on the meeting");
	for (uint64_t until = tbu_now() + 2000000000ull; tbu_now() < until && !(ua->other_said && heard);) {
		heard = rdmany_link_uc_other_poll(o);
		if (!ua->broken && a->ops->rx_next(a, &data, &len) > 0)
			break;
		usleep(100);
	}
	CHECK(ua->other_said, "the end on this link did not say that the far end runs the rings");
	CHECK(heard == 1, "the end on the rings did not hear the end on this link");
	/* no record ends a link: this end waits, unarmed, and meets a far end set as it is once the other is gone */
	CHECK(!ua->broken && !ua->armed && a->ops->rx_next(a, &data, &len) == 0, "the end on this link ended, or armed, for a record");
	rdmany_link_uc_other_close(o);
	CHECK(open_b(&b) == 0 && arm(a, b, 5000) == 1, "a far end on this link, come after one on the rings, was not met");
	stream(a, b, 200, 0);
	b->ops->close(b);
	a->ops->close(a);
}

/* The other end's process is killed: this end knows (the two are on one host), sends nothing more toward it, and
 * meets the next one. */
static void t_killed(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	struct tbu *ua;
	int pipefd[2], status;
	pid_t child;
	char c;

	clean_dir();
	sim_env_set("24,28");
	CHECK(pipe(pipefd) == 0, "pipe");
	child = fork();
	if (child == 0) {
		struct rdmany_link_end *e = NULL;

		close(pipefd[0]);
		if (rdmany_link_uc_sim.open("28", &e) || arm(e, NULL, 5000) != 1)
			_exit(1);
		if (write(pipefd[1], "k", 1) != 1)
			_exit(1);
		for (;;) {
			const uint8_t *data;
			uint32_t len;

			e->ops->rx_next(e, &data, &len);
			usleep(200);
		}
	}
	close(pipefd[1]);
	CHECK(rdmany_link_uc_sim.open("24", &a) == 0, "open");
	ua = (struct tbu *)a;
	CHECK(arm(a, NULL, 5000) == 1, "arm with the child");
	CHECK(read(pipefd[0], &c, 1) == 1, "the child did not arm");
	CHECK(a->ops->peer_gone(a) == 0, "a living peer is said gone");
	kill(child, SIGKILL);
	waitpid(child, &status, 0);
	CHECK(a->ops->peer_gone(a) == 1, "a killed peer is not said gone");
	CHECK(quiet(a, 300) == 0 && !ua->armed, "armed toward a killed peer");
	CHECK(rdmany_link_uc_sim.open("28", &b) == 0, "open after the kill");
	CHECK(arm(a, b, 2000) == 1, "the ends did not arm after the kill");
	CHECK(ua->gen == 2, "the surviving end made %u queue pairs", ua->gen);
	CHECK(a->ops->peer_gone(a) == 0, "the new peer is said gone");
	stream(a, b, 500, 0);
	a->ops->close(a);
	b->ops->close(b);
	close(pipefd[0]);
}

/* ---- the reader's findings of 2026-12-01, one scenario each (exploration notes: review-findings.md) ---- */

static int g_udp;       /* the meeting is by datagrams in this run */

/* Both ends looked at for ms milliseconds, no frame sent; 1 when a frame arrived (none may, in these tests). */
static int idle(struct rdmany_link_end *a, struct rdmany_link_end *b, unsigned ms)
{
	uint64_t until = tbu_now() + (uint64_t)ms * 1000000ull;
	const uint8_t *data;
	uint32_t len;

	while (tbu_now() < until) {
		if (a && !((struct tbu *)a)->broken && a->ops->rx_next(a, &data, &len) > 0)
			return 1;
		if (b && !((struct tbu *)b)->broken && b->ops->rx_next(b, &data, &len) > 0)
			return 1;
		usleep(100);
	}
	return 0;
}

/* Record r put at the far end's place of end u, as whoever can reach the meeting's medium would: by files written
 * there (a goodbye: the record removed), by datagrams sent to u's port from the address u expects its far end at
 * (`v4`: over IPv4 to the same port number instead). */
static void plant(struct tbu *u, const struct tbu_rec *r, uint32_t bye, int v4)
{
	struct sockaddr_in6 at;
	socklen_t alen = sizeof(at);
	struct tbu_dgram d;
	int fd;

	if (u->sock < 0) {
		if (bye)
			unlink(u->peer_path);
		else
			rec_put(u->peer_path, r);
		return;
	}
	if (getsockname(u->sock, (struct sockaddr *)&at, &alen))
		return;
	memset(&d, 0, sizeof(d));
	d.magic = TBU_DGRAM_MAGIC;
	d.version = TBU_VERSION;
	d.key = u->keyhash;
	memcpy(d.slot, u->slot, sizeof(d.slot));
	d.from_port = u->l.peer_port;
	d.bye = bye;
	d.rec = *r;
	if (v4) {
		struct sockaddr_in to;

		memset(&to, 0, sizeof(to));
		to.sin_family = AF_INET;
		to.sin_port = at.sin6_port;
		to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		fd = socket(AF_INET, SOCK_DGRAM, 0);
		if (fd >= 0 && sendto(fd, &d, sizeof(d), 0, (struct sockaddr *)&to, sizeof(to)) < 0 && errno != ECONNREFUSED)
			perror("sendto over IPv4");
	} else {
		struct sockaddr_in6 to;

		memset(&to, 0, sizeof(to));
		to.sin6_family = AF_INET6;
		to.sin6_port = at.sin6_port;
		to.sin6_addr = in6addr_loopback;
		fd = socket(AF_INET6, SOCK_DGRAM, 0);
		if (fd >= 0 && sendto(fd, &d, sizeof(d), 0, (struct sockaddr *)&to, sizeof(to)) < 0)
			perror("sendto");
	}
	if (fd >= 0)
		close(fd);
}

/* H1 (by datagrams, no key): an armed link is not ended, pinned or replaced by a datagram alone. A word of another
 * link, a record of the far end's session with the largest count and another queue pair, a record of a new session:
 * none of them changes anything while frames arrive on the pair in use, nor on an idle link whose far end answers;
 * nothing sent over IPv4 arrives at all; and a far end that really is replaced is still met. */
static void t_stranger(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	struct tbu *ua, *ub;
	struct tbu_rec r;
	uint32_t ga, gb;

	if (getenv("RDMANY_UC_MEET_KEY") || getenv("RDMANY_JOB_KEY")) {
		printf("uclink   stranger: of a meeting with no key (with one, what is not signed is not read: scenario keyed)\n");
		return;
	}
	clean_dir();
	sim_env_set("24,28");
	CHECK(open_a(&a) == 0 && open_b(&b) == 0 && arm(a, b, 5000) == 1, "open and arm");
	ua = (struct tbu *)a;
	ub = (struct tbu *)b;
	stream(a, b, 100, 0);
	ga = ua->gen;
	gb = ub->gen;
	/* over IPv4, to the port the meeting holds for IPv6: never read */
	r = ua->peer_rec;
	r.link = TBU_LINK_RINGS;
	r.session = 0x5151515151515151ull;
	plant(ua, &r, 0, 1);
	CHECK(idle(a, b, 150) == 0 && !ua->other_said && !ua->pend && ua->armed, "a datagram over IPv4 was read by the meeting");
	/* the word of another link, from where the far end's records come: this end reads it and keeps it pending
	 * (it acts on nothing); frames then arrive from the far end, and it is dropped */
	plant(ua, &r, 0, 0);
	plant(ua, &r, 0, 0);
	quiet(a, 130);
	CHECK(ua->pend == TBU_PEND_OTHER && ua->armed && !ua->other_said, "the word of another link at an armed end: pending %d, armed %d, "
	      "said %d, holds a record %d of link %u, connected %d", ua->pend, ua->armed, ua->other_said, ua->peer_have, ua->peer_rec.link,
	      ua->conn_session != 0);
	/* (the far end is kept from looking at the meeting meanwhile, so that it is the frames, and not its answer,
	 * that this end goes by: the line about a record not believed is then said) */
	ub->look_at = tbu_now() + 5000000000ull;
	stream(b, a, 400, 0);
	quiet(a, 20);           /* its meeting's next look, a few milliseconds on, sees the frames that came */
	ub->look_at = 0;
	CHECK(!ua->pend && ua->pend_said && !ua->broken && ua->armed && ua->gen == ga && ub->gen == gb && !ua->other_said,
	      "one datagram that says another link: pending %d, ended %d, armed %d, queue pairs %u and %u (were %u and %u)", ua->pend,
	      ua->broken, ua->armed, ua->gen, ub->gen, ga, gb);
	/* the far end's own session, the largest count there is, another queue pair */
	r = ua->peer_rec;
	r.seq = UINT64_MAX;
	r.gen += 7;
	r.conn_session = 0;
	plant(ua, &r, 0, 0);
	plant(ua, &r, 0, 0);
	quiet(a, 130);
	CHECK(ua->pend == TBU_PEND_GEN && ua->armed, "a forged count and queue pair at an armed end: pending %d, armed %d", ua->pend, ua->armed);
	stream(b, a, 400, 400);
	stream(a, b, 400, 100);
	quiet(a, 20);
	CHECK(!ua->pend && !ua->broken && ua->armed && ua->gen == ga && ub->gen == gb && ua->peer_rec.seq != UINT64_MAX,
	      "a forged count: pending %d, armed %d, queue pairs %u and %u (were %u and %u)", ua->pend, ua->armed, ua->gen, ub->gen, ga, gb);
	/* a new session at the far end's place, with the far end's own address */
	r = ua->peer_rec;
	r.session = 0x6262626262626262ull;
	r.gen = 1;
	r.conn_session = 0;
	r.heard_session = ua->session;
	plant(ua, &r, 0, 0);
	plant(ua, &r, 0, 0);
	quiet(a, 130);
	CHECK(ua->pend == TBU_PEND_OTHER && ua->armed, "a forged session at an armed end: pending %d, armed %d", ua->pend, ua->armed);
	stream(b, a, 400, 800);
	quiet(a, 20);
	CHECK(!ua->pend && !ua->broken && ua->armed && ua->gen == ga && ub->gen == gb, "a forged session under traffic: armed %d, queue pairs "
	      "%u and %u (were %u and %u)", ua->armed, ua->gen, ub->gen, ga, gb);
	/* an idle link: the same three, and a goodbye; the far end lives and answers, so nothing is believed */
	plant(ua, &r, 0, 0);
	plant(ua, &r, 0, 0);
	plant(ua, &r, 0, 0);
	r = ua->peer_rec;
	plant(ua, &r, 1, 0);
	CHECK(idle(a, b, 900) == 0 && ua->armed && ub->armed && ua->gen == ga && ub->gen == gb && !ua->broken && !ua->pend,
	      "an idle link whose far end lives: armed %d and %d, pending %d, queue pairs %u and %u (were %u and %u)", ua->armed, ub->armed,
	      ua->pend, ua->gen, ub->gen, ga, gb);
	stream(a, b, 200, 500);
	/* and the real thing: the far end goes without a word and another comes; it is met, after the wait */
	{
		struct rdmany_link_end *b2 = NULL;

		ub->owner = 0;          /* its close says no goodbye: a process that died */
		b->ops->close(b);
		CHECK(open_b(&b2) == 0 && arm(a, b2, 8000) == 1, "a far end that came anew after a silent death was not met");
		CHECK(ua->gen == ga + 1, "the surviving end made %u queue pairs for one new far end", ua->gen - ga);
		stream(a, b2, 200, 0);
		stream(b2, a, 200, 0);
		b2->ops->close(b2);
	}
	a->ops->close(a);
}

/* H2 (with a key): a record of an earlier session of the far end, made during this end's present session, kept and
 * put back, by files or by datagrams: it carries a valid tag and names this end's session, and is not taken (the far
 * end's later session ranks above it). Neither end replaces its queue pair, and frames go on. */
static void t_replay(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	struct tbu *ua, *ub;
	struct tbu_rec kept;
	uint32_t ga, gb;
	char *was_meet = getenv("RDMANY_UC_MEET_KEY") ? strdup(getenv("RDMANY_UC_MEET_KEY")) : NULL;

	clean_dir();
	sim_env_set("24,28");
	setenv("RDMANY_UC_MEET_KEY", "a key for the replay", 1);
	CHECK(open_a(&a) == 0 && open_b(&b) == 0 && arm(a, b, 5000) == 1, "open and arm");
	ua = (struct tbu *)a;
	stream(a, b, 100, 0);
	kept = ua->peer_rec;            /* the far end's record as this end took it: what a recorder would keep */
	CHECK((kept.flags & TBU_F_KEYED) && kept.heard_session == ua->session, "the record kept is not a signed one that names this end");
	b->ops->close(b);
	b = NULL;
	CHECK(open_b(&b) == 0 && arm(a, b, 8000) == 1, "the far end's new session was not met");
	ub = (struct tbu *)b;
	CHECK(ub->epoch > kept.epoch, "the far end's new session ranks %u, its former one %u", ub->epoch, kept.epoch);
	stream(a, b, 100, 0);
	ga = ua->gen;
	gb = ub->gen;
	for (int i = 0; i < 20; i++) {
		plant(ua, &kept, 0, 0);
		stream(a, b, 60, 100 + (uint64_t)i * 60);
		if (ua->sock < 0)
			ub->republish = 1;      /* by files the far end's own record comes back at its next word */
	}
	CHECK(!ua->broken && !ub->broken && ua->armed && ub->armed && ua->gen == ga && ub->gen == gb,
	      "20 copies of a former session's record: armed %d and %d, queue pairs %u and %u (were %u and %u)", ua->armed, ub->armed,
	      ua->gen, ub->gen, ga, gb);
	a->ops->close(a);
	b->ops->close(b);
	if (was_meet)
		setenv("RDMANY_UC_MEET_KEY", was_meet, 1);
	else
		unsetenv("RDMANY_UC_MEET_KEY");
	free(was_meet);
}

/* M1: after a far end's goodbye, a copy of its last record arms nothing, with a key and without. */
static void t_afterbye(void)
{
	char *was_meet = getenv("RDMANY_UC_MEET_KEY") ? strdup(getenv("RDMANY_UC_MEET_KEY")) : NULL;

	for (int keyed = 0; keyed < 2; keyed++) {
		struct rdmany_link_end *a = NULL, *b = NULL;
		struct tbu *ua;
		struct tbu_rec kept;

		clean_dir();
		sim_env_set("24,28");
		if (keyed)
			setenv("RDMANY_UC_MEET_KEY", "a key for the goodbye", 1);
		else
			unsetenv("RDMANY_UC_MEET_KEY");
		CHECK(open_a(&a) == 0 && open_b(&b) == 0 && arm(a, b, 5000) == 1, "open and arm");
		ua = (struct tbu *)a;
		stream(a, b, 50, 0);
		kept = ua->peer_rec;
		b->ops->close(b);
		CHECK(quiet(a, 700) == 0 && !ua->peer_have, "%s: still armed 700 ms after the far end's goodbye", keyed ? "keyed" : "no key");
		for (int i = 0; i < 3; i++)
			plant(ua, &kept, 0, 0);
		CHECK(quiet(a, 700) == 0 && !ua->peer_have, "%s: a copy of the departed end's record armed the link", keyed ? "keyed" : "no key");
		if (ua->sock < 0)
			unlink(ua->peer_path);
		b = NULL;
		CHECK(open_b(&b) == 0 && arm(a, b, 8000) == 1, "%s: a far end that came after was not met", keyed ? "keyed" : "no key");
		stream(a, b, 50, 0);
		a->ops->close(a);
		b->ops->close(b);
	}
	if (was_meet)
		setenv("RDMANY_UC_MEET_KEY", was_meet, 1);
	else
		unsetenv("RDMANY_UC_MEET_KEY");
	free(was_meet);
}

/* M3, L2: the lane's lock, the meeting's socket and its folder do not pass to a program the holder starts; a forked
 * child that closes its copy of an end leaves the record where it is, and does not wait for a thread it has not. */
static void t_inherit(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	struct tbu_other *o = NULL;
	const char *meet = getenv("RDMANY_UC_MEET");
	struct tbu *ua;
	int status = 0;
	pid_t child;

	clean_dir();
	sim_env_set("24,28");
	CHECK(open_a(&a) == 0, "open");
	ua = (struct tbu *)a;
	CHECK(fcntl(ua->lock_fd, F_GETFD) & FD_CLOEXEC, "the lock's descriptor passes to a program this one starts");
	CHECK(ua->sock < 0 || (fcntl(ua->sock, F_GETFD) & FD_CLOEXEC), "the meeting's socket passes to a program this one starts");
	CHECK(ua->dirfd < 0 || (fcntl(ua->dirfd, F_GETFD) & FD_CLOEXEC), "the meeting's folder passes to a program this one starts");
	child = fork();
	if (child == 0) {
		execlp("sleep", "sleep", "2", (char *)NULL);
		_exit(127);
	}
	usleep(300000);         /* the child is in its new program by now (between fork and exec it is still this one) */
	a->ops->close(a);
	a = NULL;
	CHECK(open_a(&a) == 0, "the lane is still held after its holder closed it, by a program the holder started");
	kill(child, SIGKILL);
	waitpid(child, &status, 0);
	/* a forked child closes its copy of the link: the parent's record stands, and the two ends still meet */
	ua = (struct tbu *)a;
	child = fork();
	if (child == 0) {
		alarm(3);
		a->ops->close(a);       /* a child's copy: the device's objects, the record and the lane stay the parent's */
		_exit(0);
	}
	waitpid(child, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a forked child's close of the link did not return (status 0x%x)", status);
	CHECK(open_b(&b) == 0 && arm(a, b, 5000) == 1, "after a forked child closed its copy, the two ends did not meet");
	b->ops->close(b);
	a->ops->close(a);
	/* the end that speaks for a cable on the rings, with its thread */
	CHECK(rdmany_link_uc_other_open("sim:0000000024|0000000028", 28, 24, meet && !strncmp(meet, "udp:", 4) ? meet : g_dir, NULL, "28 (rings)", &o) == 0 &&
	      rdmany_link_uc_other_watch(o) == 0, "the end on the rings");
	child = fork();
	if (child == 0) {
		alarm(3);
		rdmany_link_uc_other_close(o);
		_exit(0);
	}
	waitpid(child, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a forked child's close of the end on the rings hung (status 0x%x)", status);
	rdmany_link_uc_other_close(o);
}

/* M2 (the part the simulated device can show): a queue pair that must be replaced when the device has none left
 * does not end the link; it is waited for, and the far end is met once one is free. */
static void t_no_qp(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	struct tbu *ua;

	clean_dir();
	sim_env_set("24,28");
	CHECK(open_a(&a) == 0 && open_b(&b) == 0 && arm(a, b, 5000) == 1, "open and arm");
	ua = (struct tbu *)a;
	/* the device has no queue pair to give this end from now on (all held, by whoever) */
	ucdev_sim_refuse_qp(24, 1000000);
	/* the far end is replaced: this end needs a new queue pair and there is none */
	b->ops->close(b);
	b = NULL;
	CHECK(open_b(&b) == 0, "open b");
	CHECK(arm(a, b, 1500) == 0 && !ua->broken && ua->qp_said, "with no queue pair to be had: armed %d, ended %d, said %d", ua->armed,
	      ua->broken, ua->qp_said);
	ucdev_sim_refuse_qp(24, 0);
	CHECK(arm(a, b, 8000) == 1, "the far end was not met once a queue pair was free: this end armed %d, has a queue pair %d, holds a "
	      "record %d, connected %d, ended %d; the far end armed %d, holds a record %d, connected %d", ua->armed, ua->q != NULL,
	      ua->peer_have, ua->conn_session != 0, ua->broken, ((struct tbu *)b)->armed, ((struct tbu *)b)->peer_have,
	      ((struct tbu *)b)->conn_session != 0);
	stream(a, b, 100, 0);
	a->ops->close(a);
	b->ops->close(b);
}

/* H2, the link's contract: frames that were on their way when a queue pair is replaced are lost with it. Where the
 * far end's session goes on, the link says so and ends (-EIO) instead of handing out what follows a gap; with nothing
 * in flight it follows the far end's new queue pair and goes on. By files (the record is written by hand). */
static void t_gap(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	uint8_t frame[64] = { 1 }, *burst;
	size_t cap = 0;
	const uint8_t *data;
	struct tbu *ua, *ub;
	struct tbu_rec r;
	uint32_t len, ga;
	int sent = 0;

	clean_dir();
	sim_env_set("24,28");
	CHECK(open_a(&a) == 0 && open_b(&b) == 0 && arm(a, b, 5000) == 1, "open and arm");
	ua = (struct tbu *)a;
	ub = (struct tbu *)b;
	/* nothing in flight: the far end shows another queue pair of the same session, and this end follows it */
	ga = ua->gen;
	ub->gen++;                      /* as if the far end had made itself another */
	ub->conn_session = 0;
	tbu_publish(ub);
	CHECK(quiet(a, 300) == 0 && !ua->broken && ua->gen == ga + 1, "an idle link whose far end shows another queue pair: ended %d, queue "
	      "pairs made %u", ua->broken, ua->gen - ga);
	a->ops->close(a);
	b->ops->close(b);
	/* frames in flight: the far end takes none (it is not looked at), so what this end sends stays in the device */
	a = b = NULL;
	clean_dir();
	CHECK(open_a(&a) == 0 && open_b(&b) == 0 && arm(a, b, 5000) == 1, "open and arm again");
	ua = (struct tbu *)a;
	ub = (struct tbu *)b;
	if (!(ua->info.caps & UCDEV_CAP_HWFC)) {
		printf("uclink   gap: frames in flight are not to be had on a device that holds no sender back (it drops them)\n");
		a->ops->close(a);
		b->ops->close(b);
		return;
	}
	for (int i = 0; i < 2000 && a->ops->tx_ctl(a, frame, sizeof(frame)) == 0; i++)
		sent++;
	tbu_poll(ua);
	CHECK(ua->tx_posted != ua->tx_done, "%d frames sent toward an end that takes none, and none is left in the device", sent);
	/* a burst the caller is still building when the loss comes */
	burst = a->ops->tx_get(a, &cap);
	CHECK(burst && cap >= 100, "a burst could not be had");
	memset(burst, 0x6b, 100);
	r = ua->peer_rec;
	r.gen += 7;
	r.seq++;
	r.conn_session = 0;
	if (ua->mkey)
		tbu_rec_sign(ua, &r, ua->l.peer_port, 0, r.tag);
	rec_put(ua->peer_path, &r);
	{
		uint64_t until = tbu_now() + 500000000ull;
		int rc = 0, eio = 0;

		/* the meeting's turn finds the loss (as any call of the link would run it); then every call that can
		 * answer -EIO is made in turn, twice: the loss is told once, by the first of them */
		while (tbu_now() < until && !ua->broken) {
			tbu_meet(ua, tbu_now());
			usleep(100);
		}
		CHECK(ua->broken && ua->breaks == 1, "frames were lost with the far end's queue pair in a session that goes on, and the "
		      "link did not mark it (losses said %u)", ua->breaks);
		for (int twice = 0; twice < 2; twice++) {
			rc = a->ops->tx_done(a, 1);
			eio += rc == -EIO;
			CHECK(twice == 0 ? rc == -EIO : rc == 1, "tx_done after a loss, call %d: %d", twice + 1, rc);
			rc = a->ops->rx_next(a, &data, &len);
			eio += rc == -EIO;
			CHECK(rc == 0, "rx_next after the loss was told: %d", rc);
			rc = a->ops->tx_put(a, burst, 100);
			eio += rc == -EIO;
			CHECK(rc == -EAGAIN, "tx_put of a burst built before the loss, on a link that is meeting again: %d", rc);
			rc = a->ops->tx_ctl(a, frame, sizeof(frame));
			eio += rc == -EIO;
			CHECK(rc == -EAGAIN, "tx_ctl on a link that is meeting again: %d", rc);
		}
		CHECK(eio == 1 && ua->breaks == 1 && !ua->broken, "one loss was told %d times (losses said %u, still marked %d)", eio,
		      ua->breaks, ua->broken);
	}
	ub->republish = 1;      /* the far end's own word again, in place of the one written by hand */
	{
		/* the far end takes what had reached it before the loss (the frames its posted receives held), and the
		 * two ends meet again */
		uint64_t until = tbu_now() + 8000000000ull, before = 0;
		int rc;

		while (tbu_now() < until && !(ua->armed && ub->armed && ua->gen > 1 && ub->gen > 1)) {
			rc = b->ops->rx_next(b, &data, &len);
			CHECK(rc >= 0, "the far end, which lost nothing it knows of, answered %d", rc);
			before += rc == 1;
			CHECK(a->ops->rx_next(a, &data, &len) == 0, "this end answered otherwise than 'nothing now' while meeting again");
			usleep(100);
		}
		/* what had reached the far end before the loss is still its to take, in order, also after it met this
		 * end again: taken to the last one here, before anything new is sent */
		for (uint64_t quiet_until = tbu_now() + 30000000ull; tbu_now() < quiet_until;) {
			rc = b->ops->rx_next(b, &data, &len);
			CHECK(rc >= 0, "the far end answered %d", rc);
			if (rc == 1) {
				before++;
				quiet_until = tbu_now() + 30000000ull;
			}
			CHECK(a->ops->rx_next(a, &data, &len) == 0, "this end answered otherwise than 'nothing now'");
		}
		CHECK(before <= TBU_RX_SLOTS - TBU_WINDOW, "the far end took %llu frames, more than its receives held", (unsigned long long)before);
	}
	CHECK(ua->armed && ub->armed, "after a loss the two ends did not meet again: this end armed %d, the far end %d", ua->armed, ub->armed);
	/* the burst built before the loss is the caller's still: it goes now, and arrives */
	{
		uint64_t until = tbu_now() + 2000000000ull;
		int rc = a->ops->tx_put(a, burst, 100), got = 0;

		CHECK(rc == 0, "tx_put of the burst built before the loss, once the two ends met again: %d", rc);
		while (tbu_now() < until && !got) {
			rc = b->ops->rx_next(b, &data, &len);
			got = rc == 1;
			(void)a->ops->rx_next(a, &data, &len);
		}
		CHECK(got && len == 100 && data[0] == 0x6b && data[99] == 0x6b, "the burst built before the loss did not arrive as built");
	}
	stream(a, b, 300, 0);
	stream(b, a, 300, 0);
	CHECK(ua->breaks == 1 && ub->breaks <= 1, "more losses were said after the two ends met again: %u and %u", ua->breaks, ub->breaks);
	a->ops->close(a);
	b->ops->close(b);
}

/* R2-1 (by datagrams, no key): a flood of records of the session held, with its queue pair, that say it is connected
 * to nothing: the link stays armed and its frames go on (each such record is pending, and the far end's own word,
 * which it trades about every 100 ms, drops it). */
static void t_samegen(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	struct tbu *ua, *ub;
	struct tbu_rec r;
	uint64_t armed = 0, looks = 0, until;
	uint32_t ga, gb;

	if (getenv("RDMANY_UC_MEET_KEY") || getenv("RDMANY_JOB_KEY")) {
		printf("uclink   samegen: of a meeting with no key\n");
		return;
	}
	clean_dir();
	sim_env_set("24,28");
	CHECK(open_a(&a) == 0 && open_b(&b) == 0 && arm(a, b, 5000) == 1, "open and arm");
	ua = (struct tbu *)a;
	ub = (struct tbu *)b;
	stream(a, b, 100, 0);
	ga = ua->gen;
	gb = ub->gen;
	r = ua->peer_rec;
	r.conn_session = 0;
	r.conn_gen = 0;
	/* 2,000 a second for a second and a half, both ends looked at meanwhile as a back end looks at them */
	until = tbu_now() + 1500000000ull;
	for (uint64_t next = tbu_now(); tbu_now() < until;) {
		if (tbu_now() >= next) {
			plant(ua, &r, 0, 0);
			next += 500000ull;
		}
		if (idle(a, b, 0))
			break;
		usleep(50);
		looks++;
		armed += ua->armed;
	}
	CHECK(looks > 1000 && armed == looks, "under a flood of the far end's own session saying it is connected to nothing, this end was armed "
	      "%llu of %llu looks", (unsigned long long)armed, (unsigned long long)looks);
	CHECK(!ua->broken && ua->gen == ga && ub->gen == gb, "the flood cost queue pairs: %u and %u (were %u and %u)", ua->gen, ub->gen, ga, gb);
	stream(a, b, 300, 100);
	stream(b, a, 300, 0);
	a->ops->close(a);
	b->ops->close(b);
}

/* R2-2 (by datagrams, no key, the pending time at its default): the far end does not run for 0.6 s (a stopped or
 * paged-out process) while this end has frames waiting toward it, and records arrive that say the far end has
 * another queue pair. Nothing is taken for lost because it is late: the link is neither unarmed nor ended, and when
 * the far end runs again every frame arrives. */
static void t_stallgap(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	uint8_t frame[RDMANY_LINK_FRAME];
	const uint8_t *data;
	struct tbu *ua, *ub;
	struct tbu_rec r;
	uint64_t sent = 0, got = 0, until;
	char *was = getenv("RDMANY_UC_PEND_MS") ? strdup(getenv("RDMANY_UC_PEND_MS")) : NULL;
	uint32_t len, ga;

	if (getenv("RDMANY_UC_MEET_KEY") || getenv("RDMANY_JOB_KEY")) {
		printf("uclink   stallgap: of a meeting with no key\n");
		free(was);
		return;
	}
	unsetenv("RDMANY_UC_PEND_MS");
	clean_dir();
	sim_env_set("24,28");
	CHECK(open_a(&a) == 0 && open_b(&b) == 0 && arm(a, b, 5000) == 1, "open and arm");
	ua = (struct tbu *)a;
	ub = (struct tbu *)b;
	ga = ua->gen;
	if (!(ua->info.caps & UCDEV_CAP_HWFC)) {
		printf("uclink   stallgap: frames in flight are not to be had on a device that holds no sender back\n");
	} else {
		while (sent < 2000) {
			fill(frame, RDMANY_LINK_FRAME, sent);
			if (a->ops->tx_ctl(a, frame, RDMANY_LINK_FRAME))
				break;
			sent++;
		}
		tbu_poll(ua);
		CHECK(ua->tx_posted != ua->tx_done, "%llu frames sent toward an end that takes none, and none is left in the device",
		      (unsigned long long)sent);
		r = ua->peer_rec;
		r.gen += 7;
		r.conn_session = 0;
		/* 0.6 s: the far end is not looked at; this end is, and reads a forged record every 50 ms */
		until = tbu_now() + 600000000ull;
		for (uint64_t next = tbu_now(); tbu_now() < until;) {
			if (tbu_now() >= next) {
				plant(ua, &r, 0, 0);
				next += 50000000ull;
			}
			CHECK(a->ops->rx_next(a, &data, &len) == 0, "this end, whose far end only paused, answered otherwise than 'nothing now'");
			usleep(200);
		}
		CHECK(ua->armed && !ua->broken && ua->breaks == 0 && ua->gen == ga && ua->pend, "a far end paused for 0.6 s under forged "
		      "records: armed %d, ended %d, losses %u, queue pairs made %u, still pending %d", ua->armed, ua->broken, ua->breaks,
		      ua->gen - ga, ua->pend);
		/* the far end runs again: everything arrives, in order, and what was asked falls */
		for (until = tbu_now() + 10000000000ull; got < sent && tbu_now() < until;) {
			int rc = b->ops->rx_next(b, &data, &len);

			CHECK(rc >= 0, "rx_next at the far end: %d", rc);
			if (rc == 1) {
				CHECK(len == RDMANY_LINK_FRAME && same(data, len, got), "frame %llu arrived wrong", (unsigned long long)got);
				got++;
			}
			CHECK(a->ops->rx_next(a, &data, &len) == 0, "the sender received a frame nobody sent");
		}
		CHECK(got == sent, "%llu frames of %llu arrived after the far end ran again", (unsigned long long)got, (unsigned long long)sent);
		idle(a, b, 300);
		CHECK(!ua->pend && ua->armed && ub->armed && ua->breaks == 0, "after the far end spoke again: pending %d, armed %d and %d",
		      ua->pend, ua->armed, ub->armed);
	}
	a->ops->close(a);
	b->ops->close(b);
	if (was)
		setenv("RDMANY_UC_PEND_MS", was, 1);
	free(was);
}

/* R3-1 (by datagrams, no key): the pending time is the caller's own bound for a silent peer (link.h,
 * peer_silence_ns: the back end's keep-alive time-out, five seconds under the provider), not a time of the link's
 * own: a far end that does not run for 2.5 s, under forged records of another session every 100 ms, is not spoken
 * for. And the caller's word that its peer departed (its goodbye came on the link, or its keep-alive's time is up)
 * is believed at once: the far end that left in order is followed without the wait. */
static void t_bound(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	const uint8_t *data;
	struct tbu *ua, *ub;
	struct tbu_rec r;
	char *was = getenv("RDMANY_UC_PEND_MS") ? strdup(getenv("RDMANY_UC_PEND_MS")) : NULL;
	uint64_t until, t0;
	uint32_t len, ga;

	if (getenv("RDMANY_UC_MEET_KEY") || getenv("RDMANY_JOB_KEY")) {
		printf("uclink   bound: of a meeting with no key\n");
		free(was);
		return;
	}
	unsetenv("RDMANY_UC_PEND_MS");
	clean_dir();
	sim_env_set("24,28");
	CHECK(open_a(&a) == 0 && open_b(&b) == 0 && arm(a, b, 5000) == 1, "open and arm");
	ua = (struct tbu *)a;
	ub = (struct tbu *)b;
	CHECK(tbu_pend_ns(ua) == TBU_PEND_MS * 1000000ull, "with nothing said by the caller the pending time is not the default");
	a->peer_silence_ns = b->peer_silence_ns = 5000000000ull;        /* as the back end says it under the provider */
	CHECK(tbu_pend_ns(ua) == 5000000000ull, "the pending time is not the caller's bound");
	ga = ua->gen;
	r = ua->peer_rec;
	r.session = 0x7373737373737373ull;
	r.gen = 1;
	r.conn_session = 0;
	r.heard_session = ua->session;
	/* 2.5 s: the far end is not looked at; this end is, and reads a forged record every 100 ms */
	until = tbu_now() + 2500000000ull;
	for (uint64_t next = tbu_now(); tbu_now() < until;) {
		if (tbu_now() >= next) {
			plant(ua, &r, 0, 0);
			next += 100000000ull;
		}
		CHECK(a->ops->rx_next(a, &data, &len) == 0, "this end answered otherwise than 'nothing now'");
		usleep(500);
	}
	CHECK(ua->armed && !ua->broken && ua->gen == ga && ua->peer_rec.session == ub->session, "a far end paused for 2.5 s was spoken "
	      "for under a bound of 5 s: armed %d, queue pairs made %u, holds the far end's own session %d", ua->armed, ua->gen - ga,
	      ua->peer_rec.session == ub->session);
	idle(a, b, 300);
	CHECK(!ua->pend && ua->armed && ub->armed, "after the far end ran again: pending %d, armed %d and %d", ua->pend, ua->armed, ub->armed);
	stream(a, b, 100, 0);
	/* R4-1: the caller's word that its peer departed, given of a far end that was only silent (a keep-alive's time
	 * up) and goes on over the same pair: from its first frame after the word the pair is its own evidence again,
	 * and a forged record is pending like any, not believed at once */
	a->ops->peer_departed(a);
	CHECK(ua->pair_gone, "the caller's word was not taken");
	stream(b, a, 50, 0);
	plant(ua, &r, 0, 0);
	plant(ua, &r, 0, 0);
	CHECK(quiet(a, 300) == 1 && !ua->pair_gone && ua->gen == ga && ua->peer_rec.session == ub->session, "after the caller's word and "
	      "then frames from the far end, a forged record was believed: armed %d, the word still held %d, queue pairs made %u, holds "
	      "the far end's own session %d", ua->armed, ua->pair_gone, ua->gen - ga, ua->peer_rec.session == ub->session);
	idle(a, b, 300);
	CHECK(!ua->pend && ua->armed && ub->armed, "after the forged records: pending %d, armed %d and %d", ua->pend, ua->armed, ub->armed);
	/* the far end leaves in order: its goodbye is a datagram, so it is pending; the caller's word (its peer's goodbye
	 * came on the link) is believed at once */
	b->ops->close(b);
	b = NULL;
	CHECK(quiet(a, 200) == 1 && ua->pend == TBU_PEND_GONE, "a goodbye by datagram at an armed end: armed %d, pending %d", ua->armed, ua->pend);
	a->ops->peer_departed(a);
	t0 = tbu_now();
	CHECK(quiet(a, 50) == 0 && !ua->peer_have, "the caller said its peer departed, and the link still holds it: armed %d", ua->armed);
	CHECK(open_b(&b) == 0 && arm(a, b, 3000) == 1, "the next far end was not met after the caller's word");
	CHECK(tbu_now() - t0 < 2000000000ull, "the next far end was met only %.1f s after the caller's word", (tbu_now() - t0) / 1e9);
	CHECK(!ua->pair_gone, "the word of a departed peer outlived the pair it was said of");
	stream(a, b, 100, 0);
	a->ops->close(a);
	b->ops->close(b);
	if (was)
		setenv("RDMANY_UC_PEND_MS", was, 1);
	free(was);
}

/* The far host's own address (tbu_far_add, tbu_hail_take), and two ends that cannot reach each other the ordinary way:
 * neither end's records arrive where it sends them (as on a Mac where one program has no access to the local network:
 * it cannot send to the group nor hear it). One end learns the far host's address as its ping of all nodes would give
 * it; its records then reach the other end, which believes one, takes where it came from for the far host's address,
 * and answers there: the two arm. */
static void t_far(void)
{
	struct rdmany_link_end *a = NULL, *b = NULL;
	struct tbu *ua, *ub, f;
	struct in6_addr x[6], lo = in6addr_loopback;
	struct sockaddr_in6 from;
	uint8_t reply[sizeof(struct icmp6_hdr)] = { ICMP6_ECHO_REPLY }, request[sizeof(struct icmp6_hdr)] = { ICMP6_ECHO_REQUEST };

	/* the list: a believed record's source comes first; answers to the ping go behind, each once; with no room the
	 * last one goes */
	memset(&f, 0, sizeof(f));
	for (int i = 0; i < 6; i++) {
		memset(&x[i], 0, sizeof(x[i]));
		x[i].s6_addr[0] = 0xfe;
		x[i].s6_addr[1] = 0x80;
		x[i].s6_addr[15] = (uint8_t)(i + 1);
	}
	tbu_far_add(&f, &x[0], 0);
	tbu_far_add(&f, &x[1], 0);
	tbu_far_add(&f, &x[0], 0);
	CHECK(f.nfar == 2 && !f.far_heard && !memcmp(&f.far[0], &x[0], 16) && !memcmp(&f.far[1], &x[1], 16), "two answers to the ping");
	tbu_far_add(&f, &x[1], 1);
	CHECK(f.nfar == 2 && f.far_heard && !memcmp(&f.far[0], &x[1], 16) && !memcmp(&f.far[1], &x[0], 16), "a record's source goes first");
	tbu_far_add(&f, &x[2], 0);
	tbu_far_add(&f, &x[3], 0);
	tbu_far_add(&f, &x[4], 0);
	CHECK(f.nfar == TBU_FAR_MAX && !memcmp(&f.far[0], &x[1], 16) && !memcmp(&f.far[TBU_FAR_MAX - 1], &x[4], 16), "with no room the last goes");
	tbu_far_add(&f, &x[5], 1);
	CHECK(f.nfar == TBU_FAR_MAX && !memcmp(&f.far[0], &x[5], 16) && !memcmp(&f.far[1], &x[1], 16), "a new source with no room");
	/* an answer to the ping: an echo reply, from a link-local address on the cable's interface, not this end's own */
	memset(&f, 0, sizeof(f));
	f.ifindex = 7;
	f.self_have = 1;
	f.self_addr = x[0];
	memset(&from, 0, sizeof(from));
	from.sin6_family = AF_INET6;
	from.sin6_addr = x[1];
	from.sin6_scope_id = 7;
	CHECK(!tbu_hail_take(&f, request, sizeof(request), &from, sizeof(from)) && !f.nfar, "an echo request was taken for an answer");
	CHECK(!tbu_hail_take(&f, reply, 3, &from, sizeof(from)) && !f.nfar, "a cut message was taken");
	from.sin6_scope_id = 8;
	CHECK(!tbu_hail_take(&f, reply, sizeof(reply), &from, sizeof(from)) && !f.nfar, "an answer on another interface was taken");
	from.sin6_scope_id = 7;
	from.sin6_addr = x[0];
	CHECK(!tbu_hail_take(&f, reply, sizeof(reply), &from, sizeof(from)) && !f.nfar, "this end's own answer was taken");
	from.sin6_addr = lo;
	CHECK(!tbu_hail_take(&f, reply, sizeof(reply), &from, sizeof(from)) && !f.nfar, "an address that is not link-local was taken");
	from.sin6_addr = x[1];
	CHECK(tbu_hail_take(&f, reply, sizeof(reply), &from, sizeof(from)) && f.nfar == 1 && !f.far_heard, "the far host's answer was not taken");
	f.ifindex = 0;
	f.nfar = 0;
	CHECK(!tbu_hail_take(&f, reply, sizeof(reply), &from, sizeof(from)) && !f.nfar, "an answer was taken with the far address given");

	clean_dir();
	sim_env_set("24,28");
	CHECK(open_a(&a) == 0 && open_b(&b) == 0, "open");
	ua = (struct tbu *)a;
	ub = (struct tbu *)b;
	if (ua->sock < 0) {
		printf("uclink   far: the two ends by datagrams only\n");
		a->ops->close(a);
		b->ops->close(b);
		return;
	}
	/* neither end's records arrive where it sends them (and the one each sent at its open is thrown away unread, as
	 * if it had not arrived either) */
	ua->to.sin6_port = htons(9);
	ub->to.sin6_port = htons(9);
	{
		char junk[sizeof(struct tbu_dgram)];

		/* (a system may hand a datagram to its socket a moment after the send returned: macOS does on its
		 * loopback interface) */
		for (int i = 0; i < 3; i++) {
			usleep(20000);
			while (recv(ua->sock, junk, sizeof(junk), 0) > 0 || recv(ub->sock, junk, sizeof(junk), 0) > 0)
				;
		}
	}
	CHECK(arm(a, b, 400) == 0 && !ua->nfar && !ub->nfar && !ua->peer_have && !ub->peer_have, "two ends that cannot reach each other met: "
	      "armed %d and %d, addresses known %u and %u", ua->armed, ub->armed, ua->nfar, ub->nfar);
	/* b's ping found the far host */
	tbu_far_add(ub, &lo, 0);
	CHECK(arm(a, b, 5000) == 1, "the two ends did not meet through the far host's own address: armed %d and %d; a holds a record %d, b %d",
	      ua->armed, ub->armed, ua->peer_have, ub->peer_have);
	CHECK(ua->far_heard && ua->nfar == 1 && !memcmp(&ua->far[0], &lo, 16) && ua->st_uni, "the end spoken to did not take its sender's address "
	      "to answer at: %u known, heard %d, %u records sent there", ua->nfar, ua->far_heard, ua->st_uni);
	CHECK(ub->far_heard && ub->st_uni, "the end that spoke first: heard %d, %u records sent to the far host", ub->far_heard, ub->st_uni);
	stream(a, b, 300, 0);
	stream(b, a, 300, 0);
	a->ops->close(a);
	b->ops->close(b);
}

/* ---- the device's gate (tbu_gate_take): what Apple's driver was met not to survive, kept from this library's side ---- */

static long g_exiting_pid;      /* the process that tbu_pid_state is told is on its way out */

static int exiting_hook(long pid)
{
	/* (for as long as that process exists: once it is gone the system is asked, as for any) */
	return pid == g_exiting_pid && !kill((pid_t)pid, 0) ? TBU_PID_EXITING : -1;
}

struct gate_kill {
	pid_t pid;
	unsigned after_ms;
	uint64_t gone_ns;       /* CLOCK_MONOTONIC, as the simulated device's log */
};

static uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void *gate_killer(void *arg)
{
	struct gate_kill *k = arg;
	int status;

	usleep(k->after_ms * 1000u);
	kill(k->pid, SIGKILL);
	waitpid(k->pid, &status, 0);
	k->gone_ns = mono_ns();
	return NULL;
}

/* A child that opens one lane of port 24 and holds it for `hold_ms` (0: until it is killed), then closes in order or,
 * with `leave`, exits without closing. `start_ns`: it opens at that time (CLOCK_MONOTONIC), 0: at once. Its exit
 * status says whether the open came. */
static pid_t gate_child(const char *spec, unsigned hold_ms, int leave, uint64_t start_ns)
{
	pid_t c = fork();

	if (c == 0) {
		struct rdmany_link_end *l = NULL;
		int rc;

		alarm(20);
		while (start_ns && mono_ns() < start_ns)
			usleep(200);
		rc = rdmany_link_uc_sim.open(spec, &l);
		if (rc)
			_exit(1);
		if (!hold_ms)
			pause();
		usleep(hold_ms * 1000u);
		if (!leave)
			l->ops->close(l);
		_exit(0);
	}
	return c;
}

/* A child that holds the gate itself for `ms` (a record lock, as the link's). */
static pid_t gate_squat(unsigned ms)
{
	pid_t c = fork();

	if (c == 0) {
		struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
		char path[300];
		int fd;

		alarm(20);
		snprintf(path, sizeof(path), "%s/%s", g_dir, TBU_GATE_NAME);
		fd = open(path, O_RDWR | O_CREAT, 0600);
		if (fd < 0 || fcntl(fd, F_SETLKW, &fl))
			_exit(1);
		usleep(ms * 1000u);
		_exit(0);
	}
	return c;
}

/* A child that opens one lane of port 24 and then forks a child of its own, which does nothing for `ms` (a worker
 * made by fork with no exec); the opener itself then waits to be killed. */
static pid_t gate_forker(const char *spec, unsigned ms)
{
	pid_t c = fork();

	if (c == 0) {
		struct rdmany_link_end *l = NULL;

		alarm(20);
		if (rdmany_link_uc_sim.open(spec, &l))
			_exit(1);
		if (fork() == 0) {
			usleep(ms * 1000u);
			_exit(0);
		}
		pause();
		_exit(0);
	}
	return c;
}

/* The simulated device's log of its calls: do the calls of two processes ever lie inside each other's sequences? A
 * sequence is one process's calls that follow each other within 15 ms (an open with its queue pair; a close). */
static int oplog_overlaps(const char *path, int *nproc, uint64_t *first_of, long pid_of)
{
	struct { long pid; uint64_t e, l; } seq[64];
	char line[128], call[24];
	FILE *f = fopen(path, "r");
	long pids[8];
	int n = 0, np = 0, bad = 0;

	if (first_of)
		*first_of = 0;
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		unsigned long long t;
		long pid;
		char k;
		int i;

		if (sscanf(line, "%c %ld %23s %llu", &k, &pid, call, &t) != 4)
			continue;
		for (i = 0; i < np && pids[i] != pid; i++)
			;
		if (i == np && np < 8)
			pids[np++] = pid;
		if (first_of && pid == pid_of && k == 'E' && !*first_of)
			*first_of = t;
		/* the last sequence of this process, if this call follows it closely */
		for (i = n - 1; i >= 0 && seq[i].pid != pid; i--)
			;
		if (k == 'E' && (i < 0 || t > seq[i].l + 15000000ull) && n < 64) {
			seq[n].pid = pid;
			seq[n].e = seq[n].l = t;
			n++;
		} else if (i >= 0) {
			seq[i].l = t;
		}
	}
	fclose(f);
	for (int i = 0; i < n; i++)
		for (int j = i + 1; j < n; j++)
			if (seq[i].pid != seq[j].pid && seq[i].e < seq[j].l && seq[j].e < seq[i].l)
				bad++;
	*nproc = np;
	return bad;
}

/* Is there a holder's file of this device for this process (its name ends in a number the link drew)? */
static int hold_there(const char *dev, long pid)
{
	char pre[120];
	struct dirent *e;
	DIR *d = opendir(g_dir);
	int n = 0;

	snprintf(pre, sizeof(pre), "%s%s-%ld.", TBU_HOLD_PRE, dev, pid);
	while (d && (e = readdir(d)))
		n += !strncmp(e->d_name, pre, strlen(pre));
	if (d)
		closedir(d);
	return n;
}

/* A lane of port 24 whose meeting by datagrams has a port of its own: lanes share a port when their names hash
 * alike into eight, and the lane "0" is in use throughout. `cls` 1 to 7. */
static const char *gate_lane(unsigned cls)
{
	static char spec[8][16];
	unsigned want = (unsigned)((tbu_fnv("0") + cls) % 8u);
	char tag[8];

	for (unsigned i = 0; i < 1000; i++) {
		snprintf(tag, sizeof(tag), "g%u", i);
		if (tbu_fnv(tag) % 8u == want) {
			snprintf(spec[cls], sizeof(spec[cls]), "24@%s", tag);
			return spec[cls];
		}
	}
	return "24@g";
}

static void t_gate(void)
{
	struct rdmany_link_end *a = NULL, *c = NULL, *x = NULL;
	struct gate_kill k;
	char oplog[300], hold[340];
	unsigned long calls;
	uint64_t t0, first = 0;
	pthread_t th;
	pid_t p1, p2;
	int status = 0, s2 = 0, np = 0, rc;

	if (getenv("UCLINK_REAL")) {
		printf("uclink   gate: on the simulated device only\n");
		return;
	}
	clean_dir();
	sim_env_set("24,28");
	snprintf(oplog, sizeof(oplog), "%s/oplog", g_dir);

	/* 1. a held lane: its second opener is refused without one call to the device */
	CHECK(rdmany_link_uc_sim.open("24", &a) == 0, "open");
	calls = ucdev_sim_calls();
	CHECK(rdmany_link_uc_sim.open("24", &c) == -EBUSY && ucdev_sim_calls() == calls, "a held lane was opened again, or the device was called before "
	      "the lane's lock was looked at (%lu calls)", ucdev_sim_calls() - calls);

	/* 2. two processes open two lanes of one device at the same moment: their calls to the device never mix */
	unlink(oplog);
	setenv("RDMANY_UCSIM_OPLOG", oplog, 1);
	setenv("RDMANY_UCSIM_OP_MS", "30", 1);
	t0 = mono_ns() + 100000000ull;
	p1 = gate_child(gate_lane(1), 150, 0, t0);
	p2 = gate_child(gate_lane(2), 150, 0, t0);
	waitpid(p1, &status, 0);
	waitpid(p2, &s2, 0);
	CHECK(WIFEXITED(status) && !WEXITSTATUS(status) && WIFEXITED(s2) && !WEXITSTATUS(s2), "two openers at once: one did not open");
	rc = oplog_overlaps(oplog, &np, NULL, 0);
	CHECK(rc == 0 && np == 2, "two processes opening and closing one device at once: %d of their sequences of calls lay inside each "
	      "other (%d processes in the device's log)", rc, np);

	/* 3. a holder that is on its way out is waited for: nothing of the device is called until the system has
	 * released its lock; then a short wait is kept, and its file is gone */
	unlink(oplog);
	p1 = gate_child(gate_lane(1), 0, 0, 0);
	usleep(300000);         /* it has opened (its calls last 30 ms each) */
	g_exiting_pid = (long)p1;
	tbu_pid_state_hook = exiting_hook;
	k.pid = p1;
	k.after_ms = 300;
	k.gone_ns = 0;
	pthread_create(&th, NULL, gate_killer, &k);
	t0 = mono_ns();
	rc = rdmany_link_uc_sim.open(gate_lane(2), &x);
	pthread_join(th, NULL);
	CHECK(rc == 0, "the open after a dying holder: %d", rc);
	(void)oplog_overlaps(oplog, &np, &first, (long)getpid());
	CHECK(first && k.gone_ns && first >= k.gone_ns + TBU_SETTLE_NS - 20000000ull, "the device was called %.0f ms after the dying holder was "
	      "gone (a wait of %.0f ms is to be kept; the open began %.0f ms before it was gone)", ((double)first - (double)k.gone_ns) / 1e6,
	      (double)TBU_SETTLE_NS / 1e6, ((double)k.gone_ns - (double)t0) / 1e6);
	CHECK(!hold_there("ucsim24", (long)p1), "the file of a holder that died stayed");
	if (x)
		x->ops->close(x);
	x = NULL;

	/* 4. a holder that never finishes: the device is not called, the open is refused, and says so */
	p1 = gate_child(gate_lane(1), 0, 0, 0);
	usleep(300000);
	g_exiting_pid = (long)p1;
	setenv("RDMANY_UC_GATE_MS", "400", 1);
	calls = ucdev_sim_calls();
	t0 = mono_ns();
	rc = rdmany_link_uc_sim.open(gate_lane(2), &x);
	CHECK(rc == -EBUSY && ucdev_sim_calls() == calls && mono_ns() - t0 >= 380000000ull, "beside a holder that does not finish exiting: the open "
	      "answered %d after %.0f ms, with %lu calls to the device", rc, (double)(mono_ns() - t0) / 1e6, ucdev_sim_calls() - calls);
	tbu_pid_state_hook = NULL;
	kill(p1, SIGKILL);
	waitpid(p1, &status, 0);

	/* 5. the gate held by another for longer than its time: a queue pair is not replaced (the one this end has is
	 * kept, used for nothing), and a close leaves what it holds to the system: no call to the device in either */
	unsetenv("RDMANY_UCSIM_OP_MS");
	CHECK(rdmany_link_uc_sim.open(gate_lane(3), &x) == 0, "open another lane");
	p1 = gate_squat(1200);
	usleep(200000);
	calls = ucdev_sim_calls();
	rc = tbu_qp_new((struct tbu *)a);
	CHECK(rc == -EAGAIN && ((struct tbu *)a)->qp_stale && ((struct tbu *)a)->q && ucdev_sim_calls() == calls, "a queue pair's replacement while "
	      "another process holds the gate: %d, kept %d, %lu calls to the device", rc, ((struct tbu *)a)->qp_stale,
	      ucdev_sim_calls() - calls);
	{
		/* and nothing is posted on the queue pair that is kept unused */
		const uint8_t *data;
		uint64_t posted = ((struct tbu *)a)->rx_posted;
		uint32_t len;

		((struct tbu *)a)->rx_rd = ((struct tbu *)a)->rx_done;  /* (as after frames were handed out: receives would be due) */
		for (int i = 0; i < 40; i++)
			(void)a->ops->rx_next(a, &data, &len);
		CHECK(((struct tbu *)a)->rx_posted == posted, "%llu receives were posted on a queue pair kept unused",
		      (unsigned long long)(((struct tbu *)a)->rx_posted - posted));
	}
	if (x)
		x->ops->close(x);
	CHECK(ucdev_sim_calls() == calls, "a close while another process holds the gate beyond its time called the device %lu times",
	      ucdev_sim_calls() - calls);
	waitpid(p1, &status, 0);
	unsetenv("RDMANY_UC_GATE_MS");
	rc = tbu_qp_new((struct tbu *)a);
	CHECK(rc == 0 && !((struct tbu *)a)->qp_stale && ucdev_sim_calls() == calls + 2, "once the gate is free the queue pair is replaced: %d, "
	      "%lu calls", rc, ucdev_sim_calls() - calls);

	/* 6. a holder that died without closing, and is gone: its file is found free; a short wait, then the open */
	p1 = gate_child(gate_lane(1), 10, 1, 0);
	waitpid(p1, &status, 0);
	CHECK(hold_there("ucsim24", (long)p1) == 1, "a holder that left without closing left no file");
	t0 = mono_ns();
	x = NULL;
	rc = rdmany_link_uc_sim.open(gate_lane(2), &x);
	CHECK(rc == 0 && mono_ns() - t0 >= TBU_SETTLE_NS - 20000000ull && !hold_there("ucsim24", (long)p1), "after a holder that died: the open "
	      "%d after %.0f ms, its file %s", rc, (double)(mono_ns() - t0) / 1e6, hold_there("ucsim24", (long)p1) ? "still there" : "gone");
	/* a holder's file that names a process that does not exist, and is locked all the same (by a child it forked, or
	 * by whoever put the file there): no dying holder; the open neither waits for it nor is refused */
	{
		char planted[340];
		pid_t gone = fork(), locker;
		struct rdmany_link_end *y = NULL;

		if (gone == 0)
			_exit(0);
		waitpid(gone, &status, 0);      /* a process number that is no longer anybody's */
		snprintf(planted, sizeof(planted), "%s/%sucsim24-%ld", g_dir, TBU_HOLD_PRE, (long)gone);
		locker = fork();
		if (locker == 0) {
			struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
			int fd = open(planted, O_RDWR | O_CREAT, 0600);

			alarm(20);
			if (fd < 0 || fcntl(fd, F_SETLKW, &fl))
				_exit(1);
			pause();
			_exit(0);
		}
		usleep(100000);
		t0 = mono_ns();
		rc = rdmany_link_uc_sim.open(gate_lane(3), &y);
		CHECK(rc == 0 && mono_ns() - t0 < 200000000ull, "a holder's file that names nobody, locked by another process: the open answered %d "
		      "after %.0f ms", rc, (double)(mono_ns() - t0) / 1e6);
		if (y)
			y->ops->close(y);
		kill(locker, SIGKILL);
		waitpid(locker, &status, 0);
		unlink(planted);
	}
	/* R6-3: a holder that forked a child (a worker made by fork with no exec) and was then killed. The child keeps
	 * nothing of the holder's: the holder's file is found without a lock, its process gone; the next opener keeps
	 * the short wait and opens. (With a lock of the open file the child kept it, under the dead holder's number, and
	 * every opener of the device was refused after the gate's time.) */
	if (x)
		x->ops->close(x);
	x = NULL;
	setenv("RDMANY_UC_GATE_MS", "1500", 1);
	p1 = gate_forker(gate_lane(1), 3000);
	usleep(200000);
	kill(p1, SIGKILL);
	waitpid(p1, &status, 0);
	t0 = mono_ns();
	x = NULL;
	rc = rdmany_link_uc_sim.open(gate_lane(2), &x);
	CHECK(rc == 0 && mono_ns() - t0 < 1000000000ull, "after a holder that had forked a child and was killed: the open answered %d after "
	      "%.0f ms", rc, (double)(mono_ns() - t0) / 1e6);
	if (x)
		x->ops->close(x);
	x = NULL;
	unsetenv("RDMANY_UC_GATE_MS");

	/* R6-2: a dead holder's file that cannot be removed (another user's would be so): waited after once, not at
	 * every look. The folder is made read-only for the time of the looks. (Other lanes than the forker's: the child
	 * it left keeps that lane's own lock, which is a lock of the open file, until it ends.) */
	p1 = gate_child(gate_lane(4), 10, 1, 0);
	waitpid(p1, &status, 0);
	snprintf(hold, sizeof(hold), "%s/%sucsim24-%ld", g_dir, TBU_HOLD_PRE, (long)p1);
	{
		struct tbu *ua = NULL;
		struct rdmany_link_end *y = NULL;
		int first, later = 0;

		CHECK(rdmany_link_uc_sim.open(gate_lane(3), &y) == 0, "open");  /* (this open itself removes the file: made again below) */
		ua = (struct tbu *)y;
		rc = open(hold, O_WRONLY | O_CREAT, 0644);
		if (rc >= 0)
			close(rc);
		chmod(g_dir, 0500);
		first = tbu_holders_settle("test", ua->lkdir, "ucsim24", 0, 0);
		usleep(300000);
		for (int i = 0; i < 5; i++) {
			later += tbu_holders_settle("test", ua->lkdir, "ucsim24", 0, 0) != 0;
			usleep(50000);
		}
		chmod(g_dir, 0700);
		CHECK(first == -EAGAIN && later == 0 && access(hold, F_OK) == 0, "a dead holder's file that cannot be removed: the first look "
		      "answered %d, and %d of five later looks were refused", first, later);
		unlink(hold);
		if (y)
			y->ops->close(y);
	}

	/* R7-1: a holder that was killed and that its parent has not collected (a launcher slow to collect its ranks, or
	 * one that never does). It holds nothing any more: the next opener keeps the short wait and opens; it is not
	 * kept waiting for a collection that may never come, and is told nothing of a stuck driver. */
	p1 = gate_child(gate_lane(4), 0, 0, 0);
	usleep(200000);
	kill(p1, SIGKILL);
	usleep(100000);         /* gone, and not collected: this process, its parent, does not look */
	CHECK(hold_there("ucsim24", (long)p1) == 1, "the killed holder left no file");
	setenv("RDMANY_UC_GATE_MS", "1500", 1);
	t0 = mono_ns();
	x = NULL;
	rc = rdmany_link_uc_sim.open(gate_lane(2), &x);
	CHECK(rc == 0 && mono_ns() - t0 >= TBU_SETTLE_NS - 20000000ull && mono_ns() - t0 < 1000000000ull, "beside a killed holder that its parent "
	      "has not collected: the open answered %d after %.0f ms", rc, (double)(mono_ns() - t0) / 1e6);
	unsetenv("RDMANY_UC_GATE_MS");
	if (x)
		x->ops->close(x);
	x = NULL;
	waitpid(p1, &status, 0);

	/* R6-4: a holder's file with no lock on it whose process still exists and is on its way out: the device is not
	 * called while that process exists. (A process that cannot be had in that state at will: one that runs, of which
	 * the link is told that it is exiting; its file is made by hand.) */
	p1 = fork();
	if (p1 == 0) {
		alarm(20);
		pause();
		_exit(0);
	}
	snprintf(hold, sizeof(hold), "%s/%sucsim24-%ld", g_dir, TBU_HOLD_PRE, (long)p1);
	rc = open(hold, O_WRONLY | O_CREAT, 0600);
	if (rc >= 0)
		close(rc);
	g_exiting_pid = (long)p1;
	tbu_pid_state_hook = exiting_hook;
	k.pid = p1;
	k.after_ms = 400;
	k.gone_ns = 0;
	unlink(oplog);
	setenv("RDMANY_UCSIM_OPLOG", oplog, 1);
	pthread_create(&th, NULL, gate_killer, &k);
	x = NULL;
	rc = rdmany_link_uc_sim.open(gate_lane(2), &x);
	pthread_join(th, NULL);
	tbu_pid_state_hook = NULL;
	(void)oplog_overlaps(oplog, &np, &first, (long)getpid());
	CHECK(rc == 0 && first && k.gone_ns && first >= k.gone_ns, "a process on its way out whose file has no lock: the device was called %.0f "
	      "ms before that process was gone (open: %d)", k.gone_ns > first ? ((double)k.gone_ns - (double)first) / 1e6 : 0.0, rc);
	if (x)
		x->ops->close(x);
	x = NULL;
	unsetenv("RDMANY_UCSIM_OPLOG");
	/* a process that has exited and waits to be collected holds nothing any more: it is gone for the gate, on
	 * whichever system this runs (it must not be waited for: its parent may never collect it) */
	p1 = fork();
	if (p1 == 0)
		_exit(0);
	usleep(200000);
	CHECK(tbu_pid_state((long)p1, NULL) == TBU_PID_GONE, "a process that exited and is not collected is taken for %s",
	      tbu_pid_state((long)p1, NULL) == TBU_PID_ALIVE ? "alive" : "one on its way out");
	waitpid(p1, &status, 0);
	CHECK(tbu_pid_state((long)p1, NULL) == TBU_PID_GONE && tbu_pid_state((long)getpid(), NULL) == TBU_PID_ALIVE &&
	      tbu_pid_state(1, NULL) != TBU_PID_GONE, "a process that is no more, this process, or process 1 is read wrongly: %d %d %d",
	      tbu_pid_state((long)p1, NULL), tbu_pid_state((long)getpid(), NULL), tbu_pid_state(1, NULL));
	CHECK(tbu_stat_state("1234 (a prog) R 1 1234 1234 0 -1 4194564 100 0 0 0 0 0 0 0 20 0 1 0 100 0 0") == TBU_PID_EXITING &&
	      tbu_stat_state("1234 (a (odd) name) S 1 1234 1234 0 -1 4194560 100 0 0 0") == TBU_PID_ALIVE &&
	      tbu_stat_state("1234 (z) Z 1 1234 1234 0 -1 4227084 0 0 0 0") == TBU_PID_GONE && tbu_stat_state("garbage") == TBU_PID_ALIVE,
	      "a process's line is read wrongly (the flag of a process that is exiting, a zombie, a name with brackets)");

	/* and one that closes in order leaves none (this process, whose close of one lane was made without a call to
	 * the device, keeps its own for as long as it lives: what it left in the device is still there) */
	if (x)
		x->ops->close(x);
	a->ops->close(a);
	CHECK(hold_there("ucsim24", (long)getpid()) == 1, "this process left something in the device without a call, and its holder file is "
	      "gone (or it has several: %d)", hold_there("ucsim24", (long)getpid()));
	p1 = gate_child(gate_lane(6), 10, 0, 0);
	waitpid(p1, &status, 0);
	CHECK(WIFEXITED(status) && !WEXITSTATUS(status) && !hold_there("ucsim24", (long)p1), "a process that opened and closed in order: status "
	      "%d, its holder file %s", status, hold_there("ucsim24", (long)p1) ? "still there" : "gone");
	unsetenv("RDMANY_UCSIM_OPLOG");

	/* 7. what a launcher's ranks see: eight processes open eight lanes of one device at the same moment, hold them a
	 * moment and close. Each waits its turn at the gate; the last one's open is far inside the gate's time. (By files:
	 * by datagrams eight lanes do not have eight ports.) */
	if (getenv("RDMANY_UC_MEET") && !strncmp(getenv("RDMANY_UC_MEET"), "udp:", 4)) {
		printf("uclink   gate: eight openers at once: by files only\n");
		return;
	}
	{
		pid_t kid[8];
		char path[340];
		double worst = 0, sum = 0, one = 0;
		int got = 0;

		t0 = mono_ns();
		x = NULL;
		rc = rdmany_link_uc_sim.open("24@one", &x);
		one = (double)(mono_ns() - t0) / 1e6;
		if (x)
			x->ops->close(x);
		t0 = mono_ns() + 150000000ull;
		for (int i = 0; i < 8; i++) {
			kid[i] = fork();
			if (kid[i] == 0) {
				struct rdmany_link_end *l = NULL;
				char spec[24];
				uint64_t b;
				FILE *f;

				alarm(20);
				snprintf(spec, sizeof(spec), "24@m%d", i);
				snprintf(path, sizeof(path), "%s/open-%d.ms", g_dir, i);
				while (mono_ns() < t0)
					usleep(100);
				b = mono_ns();
				if (rdmany_link_uc_sim.open(spec, &l))
					_exit(1);
				if ((f = fopen(path, "w"))) {
					fprintf(f, "%.3f\n", (double)(mono_ns() - b) / 1e6);
					fclose(f);
				}
				usleep(50000);
				l->ops->close(l);
				_exit(0);
			}
		}
		for (int i = 0; i < 8; i++) {
			FILE *f;
			double ms = 0;

			waitpid(kid[i], &status, 0);
			snprintf(path, sizeof(path), "%s/open-%d.ms", g_dir, i);
			if (WIFEXITED(status) && !WEXITSTATUS(status) && (f = fopen(path, "r"))) {
				if (fscanf(f, "%lf", &ms) == 1) {
					got++;
					sum += ms;
					if (ms > worst)
						worst = ms;
				}
				fclose(f);
			}
		}
		printf("uclink   gate: one open of the simulated device alone: %.2f ms; eight processes opening one device at the same "
		       "moment: mean %.2f ms, the last one %.2f ms (the gate's time: %.0f ms)\n", one, got ? sum / got : 0, worst,
		       (double)tbu_gate_max_ns() / 1e6);
		CHECK(rc == 0 && got == 8 && worst < (double)tbu_gate_max_ns() / 1e6 / 10, "eight openers at once: %d opened, the last after "
		      "%.1f ms", got, worst);
	}
}

/* The gate's file and a lane's lock are made by whichever process comes first, and two may come at the same instant:
 * the two ends of a pair in a folder made for them (every scenario of the engine's test), the first two programs
 * after a host's restart. macOS then answers one of two openat(O_CREAT) on a folder's descriptor with "no such file"
 * for a file that exists (met in the engine's suite on a Mac: two scenarios failed at their open). That is no reason
 * to refuse an open; and a gate that cannot be had is never a reason to call a device without it. */

/* two processes at the same instant, each doing `what` (0: takes the gate of the folder and drops it; 1: takes the
 * lock of one lane and keeps it 5 ms): what each one got, as exit codes (0 had it, 1 the lane is held, 2 refused) */
static void mk_pair(const char *dir, int what, int got[2])
{
	struct tbu u;
	pid_t pid[2];
	int p[2], st;
	char c;

	memset(&u, 0, sizeof(u));
	u.lock_fd = -1;
	snprintf(u.devname, sizeof(u.devname), "mk");
	snprintf(u.l.spec, sizeof(u.l.spec), "gatemake");
	if (pipe(p)) {
		got[0] = got[1] = 2;
		return;
	}
	fflush(stdout);
	fflush(stderr);
	for (int k = 0; k < 2; k++) {
		if (!(pid[k] = fork())) {
			int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC), rc;

			close(p[1]);
			alarm(20);
			/* the start: both reads return when the parent closes its end */
			(void)!read(p[0], &c, 1);
			if (what == 0) {
				rc = dfd < 0 ? -errno : tbu_gate_take("gatemake", dfd, 1, 0);
				if (!rc)
					tbu_gate_drop();
			} else {
				/* (the loser's line "another process holds this lane" is the expected one: not printed 300 times) */
				int nul = open("/dev/null", O_WRONLY), keep = dup(2);

				if (nul >= 0 && keep >= 0)
					dup2(nul, 2);
				rc = dfd < 0 ? -errno : tbu_lane_lock(&u, dfd, "0");
				if (rc && rc != -EBUSY && keep >= 0) {
					dup2(keep, 2);
					fprintf(stderr, "  gatemake: a lane's lock was refused: %s\n", strerror(-rc));
				}
				if (!rc)
					usleep(5000);
			}
			_exit(rc == 0 ? 0 : rc == -EBUSY ? 1 : 2);
		}
	}
	close(p[0]);
	usleep(300);            /* both at their read */
	close(p[1]);
	for (int k = 0; k < 2; k++) {
		waitpid(pid[k], &st, 0);
		got[k] = WIFEXITED(st) ? WEXITSTATUS(st) : 2;
	}
}

static int g_mk_mode, g_mk_asked, g_mk_made;

/* What the system answers in place of openat, for the gate's file and a lane's lock. Modes 1 and 2: the asking that
 * would make the file loses to another process's creation, as on macOS ("no such file", mode 1) or as the manual
 * says for O_EXCL ("the file exists", mode 2), and the file is there afterwards as the winner left it. Mode 3: "no
 * such file" to every asking for the gate's name, as in a folder that was removed. Mode 4: the gate's file is there
 * at one look and gone at the next for ever, as when another user makes and removes it as fast as it is looked at. */
static int mk_hook(int dirfd, const char *name, int flags, mode_t mode)
{
	int gate = !strcmp(name, TBU_GATE_NAME), bit = gate ? 1 : 2;

	if (!gate && strncmp(name, "uclock-", 7))
		return openat(dirfd, name, flags, mode);
	if (g_mk_mode >= 3) {
		if (!gate)
			return openat(dirfd, name, flags, mode);
		g_mk_asked++;
		errno = g_mk_mode == 4 && (flags & O_CREAT) ? EEXIST : ENOENT;
		return -1;
	}
	g_mk_asked++;
	if (g_mk_mode < 3 && (flags & O_CREAT) && !(g_mk_made & bit)) {
		int fd = openat(dirfd, name, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);     /* the winner's file */

		if (fd >= 0)
			close(fd);
		g_mk_made |= bit;
		errno = g_mk_mode == 2 ? EEXIST : ENOENT;
		return -1;
	}
	return openat(dirfd, name, flags, mode);
}

/* The same by the system's answers, one at a time, where no second process is needed to lose the race. */
static void gatemake_answers(void)
{
	struct rdmany_link_end *a = NULL, *x = NULL;
	unsigned long calls;
	uint64_t t0;
	char sub[320];
	int dfd, rc;

	/* 3. the asking that would make the gate's file loses to another process's creation: the gate is had all the same */
	for (int mode = 1; mode <= 2; mode++) {
		clean_dir();
		dfd = open(g_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		CHECK(dfd >= 0, "the folder");
		g_mk_mode = mode;
		g_mk_asked = g_mk_made = 0;
		tbu_openat_hook = mk_hook;
		rc = tbu_gate_take("gatemake", dfd, 1, 0);
		tbu_openat_hook = NULL;
		if (!rc)
			tbu_gate_drop();
		close(dfd);
		CHECK(rc == 0 && g_mk_made == 1 && g_mk_asked <= 4, "the gate's file was made by another process at the same instant (the system "
		      "answered \"%s\" to this one): the gate was %s (%d, after %d askings)", mode == 1 ? "no such file" : "the file exists",
		      rc ? "refused" : "had", rc, g_mk_asked);
	}

	/* 4. the same for a link's open, its lane's lock and the gate both: it opens */
	clean_dir();
	sim_env_set("24,28");
	g_mk_mode = 1;
	g_mk_asked = g_mk_made = 0;
	tbu_openat_hook = mk_hook;
	rc = rdmany_link_uc_sim.open("24", &a);
	tbu_openat_hook = NULL;
	CHECK(rc == 0 && g_mk_made == 3, "a link's open, the lane's lock and the gate's file both made by another process at the same instant: "
	      "%d (made %d)", rc, g_mk_made);

	/* 5. a gate that cannot be opened at all (every look says "no such file"; or the file is there at one look and
	 * gone at the next, for ever): the open is refused after a bounded number of askings, at once, and the device is
	 * not called once */
	for (int mode = 3; mode <= 4; mode++) {
		g_mk_mode = mode;
		g_mk_asked = 0;
		calls = ucdev_sim_calls();
		t0 = tbu_now();
		tbu_openat_hook = mk_hook;
		rc = rdmany_link_uc_sim.open("28", &x);
		tbu_openat_hook = NULL;
		CHECK(rc == (mode == 3 ? -ENOENT : -EEXIST) && ucdev_sim_calls() == calls && g_mk_asked == 2 * TBU_MAKE_TRIES &&
		      tbu_now() - t0 < 1000000000ull, "the gate's file could not be opened (%s): the open answered %d, with %lu calls to the "
		      "device, %d askings, %.0f ms", mode == 3 ? "never there" : "there and gone at every look", rc, ucdev_sim_calls() - calls,
		      g_mk_asked, (double)(tbu_now() - t0) / 1e6);
	}
	rdmany_link_uc_sim.close(a);
	/* and in a folder that was removed under the descriptor */
	snprintf(sub, sizeof(sub), "%s/gone", g_dir);
	CHECK(mkdir(sub, 0700) == 0 && (dfd = open(sub, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0 && rmdir(sub) == 0, "a folder, removed");
	rc = tbu_gate_take("gatemake", dfd, 1, 0);
	if (!rc)
		tbu_gate_drop();
	close(dfd);
	CHECK(rc == -ENOENT, "the gate in a folder that was removed: %d", rc);

	/* 6. what stands at the gate's name and is no lock file is refused as it was when the file was opened by one
	 * call, each without a wait and with nothing made or written elsewhere: a FIFO, a symbolic link to a file, one to
	 * nothing, a folder, a file this user may not write (another user's would be so; not as root, who may) */
	for (int kind = 0; kind < (geteuid() ? 5 : 4); kind++) {
		static const char *const names[] = { "a FIFO", "a symbolic link to a file", "a symbolic link to nothing", "a folder",
						     "a file this user may not write" };
		char gate[320], target[320];
		struct stat st;
		pid_t child;
		int status = 0, fd = -1;

		clean_dir();
		snprintf(gate, sizeof(gate), "%s/%s", g_dir, TBU_GATE_NAME);
		snprintf(target, sizeof(target), "%s/a-file-of-this-test", g_dir);
		if (kind == 0)
			CHECK(mkfifo(gate, 0666) == 0, "mkfifo");
		else if (kind == 1)
			CHECK((fd = open(target, O_WRONLY | O_CREAT | O_TRUNC, 0600)) >= 0 && write(fd, "kept", 4) == 4 && close(fd) == 0 &&
			      symlink(target, gate) == 0, "a link to a file");
		else if (kind == 2)
			CHECK(symlink(target, gate) == 0, "a link to nothing");
		else if (kind == 3)
			CHECK(mkdir(gate, 0755) == 0, "mkdir");
		else
			CHECK((fd = open(gate, O_WRONLY | O_CREAT, 0444)) >= 0 && fchmod(fd, 0444) == 0 && close(fd) == 0, "a file not to be written");
		fflush(stdout);
		fflush(stderr);
		child = fork();
		if (child == 0) {
			int d = open(g_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

			alarm(3);       /* a hang is seen and ended */
			_exit(d >= 0 && tbu_gate_take("gatemake", d, 1, 0) < 0 ? 0 : 1);
		}
		waitpid(child, &status, 0);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "%s at the gate's name: the gate %s", names[kind],
		      WIFSIGNALED(status) ? "hung (ended by its alarm after 3 s)" : "was had");
		if (kind == 1)
			CHECK(stat(target, &st) == 0 && st.st_size == 4, "the file a symbolic link named was written (size %lld)", (long long)st.st_size);
		if (kind == 2)
			CHECK(lstat(target, &st) != 0, "the file a symbolic link named was made");
		if (kind == 4)
			CHECK(stat(gate, &st) == 0 && (st.st_mode & 0777) == 0444, "the mode of a file that could not be written was changed (%o)",
			      (unsigned)(st.st_mode & 0777));
	}
}

static void t_gatemake(void)
{
	char sub[320], cmd[400];
	int rc = 0, got[2], refused = 0, had = 0, rounds = 300;

	if (getenv("UCLINK_REAL")) {
		printf("uclink   gatemake: on the simulated device only\n");
		return;
	}
	if (getenv("UCLINK_MAKE_ROUNDS"))
		rounds = atoi(getenv("UCLINK_MAKE_ROUNDS"));
	clean_dir();

	/* 1. for real: two processes take the gate of a new folder at the same instant, as the two ends of a pair do */
	for (int i = 0; i < rounds; i++) {
		snprintf(sub, sizeof(sub), "%s/mk-%d", g_dir, i);
		CHECK(mkdir(sub, 0700) == 0, "mkdir");
		mk_pair(sub, 0, got);
		refused += (got[0] != 0) + (got[1] != 0);
		snprintf(cmd, sizeof(cmd), "rm -rf '%s'", sub);
		CHECK(system(cmd) == 0, "rm");
	}
	CHECK(refused == 0, "two processes taking the gate of a new folder at the same instant, %d times: %d of %d were refused", rounds,
	      refused, 2 * rounds);

	/* 2. and the lock of one lane: one has it, the other is told it is held (or has it after the first), never else */
	for (int i = 0; i < rounds; i++) {
		snprintf(sub, sizeof(sub), "%s/mk-%d", g_dir, i);
		CHECK(mkdir(sub, 0700) == 0, "mkdir");
		mk_pair(sub, 1, got);
		rc += (got[0] == 2) + (got[1] == 2);
		had += (got[0] == 0) + (got[1] == 0);
		snprintf(cmd, sizeof(cmd), "rm -rf '%s'", sub);
		CHECK(system(cmd) == 0, "rm");
	}
	CHECK(rc == 0 && had >= rounds, "two processes taking the lock of one lane in a new folder at the same instant, %d times: %d were "
	      "refused for another reason than a held lane, %d had it", rounds, rc, had);
	printf("uclink   gatemake: two processes at the same instant in a new folder, %d times: the gate refused %d of %d, a lane's lock "
	       "refused otherwise than as held %d of %d\n", rounds, refused, 2 * rounds, rc, 2 * rounds);
	gatemake_answers();
}

/* A holder that lives for days. The systems' cleaners of temporary folders delete lock files that nothing touched
 * for days, open and locked or not (macOS's tmp_cleaner after three days, systemd-tmpfiles after ten): a holder's
 * file would go under a holder that still has the device, and the next opener would see no holder. So a holder
 * renews its files' times at a long interval (here 200 ms by the test's setting), and makes again what was removed
 * under it. */

/* The folder of a host's locks is opened once in a process and kept (tbu_lk_host): a test that names another
 * through the setting, as a new process would find it, forgets the kept one first. */
#if defined(TBU_LK_HOST_KEPT) && TBU_LK_HOST_KEPT >= 2
#define LK_KEPT_FD()    (tbu_g_lkhost ? tbu_g_lkhost->fd : -1)
#elif defined(TBU_LK_HOST_KEPT)
#define LK_KEPT_FD()    (tbu_g_lkhost >= 0 ? tbu_g_lkhost / 2 : -1)
#else
#define LK_KEPT_FD()    (-1)
#endif

static void lk_forget(void)
{
#if defined(TBU_LK_HOST_KEPT) && TBU_LK_HOST_KEPT >= 2
	if (tbu_g_lkhost && tbu_fd_is(tbu_g_lkhost->fd, tbu_g_lkhost->dev, tbu_g_lkhost->ino))
		close(tbu_g_lkhost->fd);
	tbu_g_lkhost = NULL;
#elif defined(TBU_LK_HOST_KEPT)
	if (tbu_g_lkhost >= 0)
		close(tbu_g_lkhost / 2);
	tbu_g_lkhost = -1;
#endif
}

/* the names in a folder */
static int lk_names(const char *dir)
{
	struct dirent *e;
	DIR *d = opendir(dir);
	int n = 0;

	while (d && (e = readdir(d)))
		n += strcmp(e->d_name, ".") && strcmp(e->d_name, "..");
	if (d)
		closedir(d);
	return n;
}

/* A child that opens one lane of port 24 and polls it until it is killed (the link's periodic look runs from its
 * polls); what it says goes to `errfile`. */
static pid_t keep_child(const char *spec, const char *errfile)
{
	pid_t c;

	fflush(stdout);
	fflush(stderr);
	c = fork();
	if (c == 0) {
		struct rdmany_link_end *l = NULL;
		const uint8_t *data;
		uint32_t len;
		int fd = open(errfile, O_WRONLY | O_CREAT | O_APPEND, 0600);

		if (fd >= 0)
			dup2(fd, 2);
		alarm(30);
		if (rdmany_link_uc_sim.open(spec, &l))
			_exit(1);
		for (;;) {
			struct tbu *u = (struct tbu *)l;
			static int theirs[3] = { -1, -1, -1 }, errs;
			char trig[320], look[320];
			int rc = l->ops->rx_next(l, &data, &len);

			/* a link that answers an error at every call has stopped using its device: the child ends with 7 */
			errs = rc == -EIO ? errs + 1 : 0;
			if (errs >= 3)
				_exit(7);
			/* told so (a file appears), the child does what a careless program does: it closes the descriptors
			 * this link keeps for its locks (the folder's, the lane's, the holder file's) and opens files of
			 * its own, which get those numbers; it goes on when the file is removed */
			snprintf(trig, sizeof(trig), "%s/close-your-locks", g_dir);
			if (!access(trig, F_OK)) {
				int nfd = 0, fds[3];

				fds[nfd++] = u->lock_fd;
				fds[nfd++] = u->lkdir;
				for (unsigned i = 0; i < sizeof(tbu_g_hold) / sizeof(tbu_g_hold[0]); i++)
					if (tbu_g_hold[i].refs && nfd < 3)
						fds[nfd++] = tbu_g_hold[i].fd;
				for (int i = 0; i < nfd; i++)
					close(fds[i]);
				for (int i = 0; i < 3; i++)
					theirs[i] = open("/dev/null", O_RDONLY);
				fprintf(stderr, "child: closed %d descriptors of the link's; its own files got the numbers %d %d %d\n", nfd,
					theirs[0], theirs[1], theirs[2]);
				while (!access(trig, F_OK))
					usleep(1000);
			}
			/* asked (another file), it says whether its own files are still open: the link must not have
			 * closed numbers that are the program's by now */
			snprintf(look, sizeof(look), "%s/are-your-files-open", g_dir);
			if (!access(look, F_OK)) {
				struct stat st, nul;
				int ok = !stat("/dev/null", &nul);

				for (int i = 0; i < 3; i++)
					ok = ok && !fstat(theirs[i], &st) && st.st_rdev == nul.st_rdev;
				fprintf(stderr, "child: the program's own files are %s\n", ok ? "still open" : "NOT ALL OPEN ANY MORE");
				unlink(look);
			}
			usleep(1000);
		}
	}
	return c;
}

/* waits (up to `ms`) until a file is gone, or until it is there (`there`) */
static int keep_wait(const char *path, int there, unsigned ms)
{
	for (unsigned i = 0; i < ms; i++) {
		if (!access(path, F_OK) == !!there)
			return 0;
		usleep(1000);
	}
	return -1;
}

/* the one name in the test's folder that begins so (its path in `out`): 1, or 0 when there is none */
static int keep_find(const char *pre, char *out, size_t n)
{
	struct dirent *e;
	DIR *d = opendir(g_dir);
	int got = 0;

	while (d && (e = readdir(d)))
		if (!strncmp(e->d_name, pre, strlen(pre))) {
			snprintf(out, n, "%s/%s", g_dir, e->d_name);
			got++;
		}
	if (d)
		closedir(d);
	return got == 1;
}

/* a file's times set back five days (what a file that nothing touched since looks like); how old it is now, in days */
static int keep_age_back(const char *path)
{
	struct timespec ts[2];

	clock_gettime(CLOCK_REALTIME, &ts[0]);
	ts[0].tv_sec -= 5 * 86400;
	ts[1] = ts[0];
	return utimensat(AT_FDCWD, path, ts, 0);
}

static double keep_age_days(const char *path)
{
	struct timespec now;
	struct stat st;

	clock_gettime(CLOCK_REALTIME, &now);
	if (stat(path, &st))
		return -1;
	return (double)(now.tv_sec - st.st_mtime) / 86400.0;
}

/* how many lines of a file hold these words */
static int keep_said(const char *path, const char *words)
{
	char line[1024];
	FILE *f = fopen(path, "r");
	int n = 0;

	while (f && fgets(line, sizeof(line), f))
		n += strstr(line, words) != NULL;
	if (f)
		fclose(f);
	return n;
}

static void t_keepfiles(void)
{
	struct rdmany_link_end *x = NULL;
	struct tbu u1;
	struct stat st;
	char err[320], hold[520], lane[520], other[320], pre[120];
	unsigned long calls;
	uint64_t t0;
	mode_t old;
	pid_t p;
	/* UCLINK_KEEP_FROM=2, 3, 8 or 9: the checks of the parts before that one are not made where they would fail on
	 * an older link (their steps are): for whoever wants to see a later part fail by itself */
	int status = 0, rc, from = getenv("UCLINK_KEEP_FROM") ? atoi(getenv("UCLINK_KEEP_FROM")) : 0;

	if (getenv("UCLINK_REAL")) {
		printf("uclink   keepfiles: on the simulated device only\n");
		return;
	}
	lk_forget();
	unsetenv("RDMANY_UC_LOCK_DIR");
	snprintf(err, sizeof(err), "%s/keep-err.txt", g_dir);

	/* 0. by itself the interval is an hour: in half a second nothing is renewed (the test's setting does it below) */
	clean_dir();
	sim_env_set("24,28");
	unsetenv("RDMANY_UC_TOUCH_MS");
	p = keep_child(gate_lane(1), err);
	usleep(300000);         /* it has opened */
	snprintf(pre, sizeof(pre), "%sucsim24-%ld.", TBU_HOLD_PRE, (long)p);
	CHECK(keep_find(pre, hold, sizeof(hold)) && keep_find("uclock-ucsim24-", lane, sizeof(lane)), "the holder's two files");
	CHECK(keep_age_back(hold) == 0 && keep_age_back(lane) == 0, "times set back");
	usleep(500000);
	rc = keep_age_days(hold) > 4 && keep_age_days(lane) > 4;
	kill(p, SIGKILL);
	waitpid(p, &status, 0);
	CHECK(rc, "with the interval at its own value (an hour) the files were renewed within half a second");

	/* 1. a holder renews the times of its holder file and of its lane's lock */
	clean_dir();
	sim_env_set("24,28");
	setenv("RDMANY_UC_TOUCH_MS", "200", 1);
	p = keep_child(gate_lane(1), err);
	unsetenv("RDMANY_UC_TOUCH_MS");
	usleep(300000);
	snprintf(pre, sizeof(pre), "%sucsim24-%ld.", TBU_HOLD_PRE, (long)p);
	CHECK(keep_find(pre, hold, sizeof(hold)) && keep_find("uclock-ucsim24-", lane, sizeof(lane)), "the holder's two files");
	CHECK(keep_age_back(hold) == 0 && keep_age_back(lane) == 0, "times set back");
	usleep(600000);
	if (from <= 1 && !(keep_age_days(hold) < 1 && keep_age_days(lane) < 1)) {
		kill(p, SIGKILL);
		waitpid(p, &status, 0);
	}
	CHECK(from > 1 || (keep_age_days(hold) < 1 && keep_age_days(lane) < 1), "a holder's files that nothing touched for five days were not renewed by "
	      "the holder: its holder file is %.1f days old, its lane's lock %.1f (a system's cleaner of temporary files deletes them "
	      "under it)", keep_age_days(hold), keep_age_days(lane));

	/* 2. its holder file removed under it (a cleaner while it was stopped, a user's rm): made again, said, and an
	 * opener sees the holder: told that it is on its way out, the opener waits for it and calls no device. The
	 * file has a second name meanwhile (a hard link, which another user can give a file): the removal is seen by
	 * the name, where a count of the file's names would not see it */
	snprintf(other, sizeof(other), "%s/a-second-name-of-the-holder-file", g_dir);
	CHECK(link(hold, other) == 0, "a second name");        /* (the file's link count then never reaches 0) */
	CHECK(unlink(hold) == 0, "unlink");
	usleep(600000);
	rc = keep_find(pre, hold, sizeof(hold));
	if (rc) {
		g_exiting_pid = (long)p;
		tbu_pid_state_hook = exiting_hook;
		setenv("RDMANY_UC_GATE_MS", "400", 1);
		calls = ucdev_sim_calls();
		t0 = mono_ns();
		rc = rdmany_link_uc_sim.open(gate_lane(2), &x);
		tbu_pid_state_hook = NULL;
		unsetenv("RDMANY_UC_GATE_MS");
		rc = rc == -EBUSY && ucdev_sim_calls() == calls && mono_ns() - t0 >= 380000000ull ? 1 : rc ? rc : -1;
	}
	if (from <= 2 && rc != 1) {
		kill(p, SIGKILL);
		waitpid(p, &status, 0);
	}
	CHECK(from > 2 || (rc == 1 && keep_said(err, "made again as") == 1), "a holder file removed under its holder: %s (%d; the holder said so %d "
	      "times)", rc == 0 ? "not made again" : "made again, but an opener beside that holder on its way out did not wait for it", rc,
	      keep_said(err, "made again as"));

	/* 3. its lane's lock removed under it: taken again by its name, and a second opener of the lane is refused as
	 * before, without a call to the device */
	snprintf(other, sizeof(other), "%s/a-second-name-of-the-lane-lock", g_dir);
	CHECK(link(lane, other) == 0, "a second name");
	CHECK(unlink(lane) == 0, "unlink");
	usleep(600000);
	calls = ucdev_sim_calls();
	rc = rdmany_link_uc_sim.open(gate_lane(1), &x);
	calls = ucdev_sim_calls() - calls;
	if (rc != -EBUSY || calls) {
		if (!rc)
			x->ops->close(x);
		x = NULL;
		kill(p, SIGKILL);
		waitpid(p, &status, 0);
	}
	CHECK(rc == -EBUSY && !calls, "a lane's lock removed under its holder: a second opener of the lane got %d (0: it has the lane "
	      "beside its holder), with %lu calls to the device", rc, calls);

	/* 4. the limit, as it is: a lane whose lock was removed and that another program took before the holder's next
	 * look has two holders; the first says so once and goes on */
	kill(p, SIGSTOP);
	CHECK(unlink(lane) == 0, "unlink");
	rc = rdmany_link_uc_sim.open(gate_lane(1), &x);
	kill(p, SIGCONT);
	usleep(700000);
	if (!rc)
		x->ops->close(x);
	x = NULL;
	kill(p, SIGKILL);
	waitpid(p, &status, 0);
	/* (by datagrams to one address the second opener cannot have the meeting's port, which the first still holds:
	 * it is refused there, the limit does not arise, and the first takes its lane's lock again; by datagrams to a
	 * group the port is shared and it is as by files) */
	if (rc == -EADDRINUSE && g_udp)
		CHECK(keep_said(err, "could not be locked again by its name") == 0 && keep_said(err, "taken again by its name") == 2,
		      "a lane whose lock was removed while its holder was stopped, by datagrams: the second opener was refused the "
		      "meeting's port; the holder said %d times that it took its lane's lock again (2 expected: part 3 and this one) "
		      "and %d times that it could not", keep_said(err, "taken again by its name"),
		      keep_said(err, "could not be locked again by its name"));
	else
		CHECK(rc == 0 && keep_said(err, "could not be locked again by its name") == 1, "a lane whose lock was removed while its "
		      "holder was stopped: another opener got %d, and the holder said %d times that it could not lock the lane again", rc,
		      keep_said(err, "could not be locked again by its name"));

	/* 5. the lock of a lane of a host's device is writable by every user whatever the umask, as the gate's file: a
	 * holder that does not own it must be able to renew its times */
	memset(&u1, 0, sizeof(u1));
	u1.lock_fd = -1;
	snprintf(u1.devname, sizeof(u1.devname), "keeptest%ld", (long)getpid());
	snprintf(u1.l.spec, sizeof(u1.l.spec), "keeptest");
	snprintf(lane, sizeof(lane), "/tmp/rdmany-lane-%s-0.lock", u1.devname);
	unlink(lane);
	old = umask(077);
	rc = tbu_lane_lock(&u1, -1, "0");
	umask(old);
	st.st_mode = 0;
	if (!rc) {
		(void)stat(lane, &st);
		close(u1.lock_fd);
	}
	unlink(lane);
	CHECK(rc == 0 && (st.st_mode & 0777) == 0666, "the lock of a lane of a host's device, made under a umask of 077: %d, mode %o", rc,
	      (unsigned)(st.st_mode & 0777));

	/* 6. R11-1: the setting that names the folder of the locks, changed inside the process after an open, changes
	 * nothing. The look asks where the locks were made: it takes nothing for removed, moves nothing, and repairs a
	 * real removal there; the gate and the holder file's end stay there too. (Asked in the folder the setting names
	 * now, the look found nothing, took the lane again there and left the first folder's lane free.) */
	{
		char a[300], b[300], gate[400];
		int na, nb;

		clean_dir();
		snprintf(a, sizeof(a), "%s/locks-a", g_dir);
		snprintf(b, sizeof(b), "%s/locks-b", g_dir);
		CHECK(mkdir(a, 0700) == 0 && mkdir(b, 0700) == 0, "two folders");
		lk_forget();
		setenv("RDMANY_UC_LOCK_DIR", a, 1);
		memset(&u1, 0, sizeof(u1));
		u1.lock_fd = -1;
		u1.lkdir = -1;
		snprintf(u1.devname, sizeof(u1.devname), "keeptest%ld", (long)getpid());
		snprintf(u1.l.spec, sizeof(u1.l.spec), "keeptest");
		snprintf(u1.slot, sizeof(u1.slot), "0");
		CHECK(tbu_lane_lock(&u1, -1, "0") == 0 && tbu_hold_get("keeptest", -1, u1.devname) == 0, "a lane and a holder file in the "
		      "folder the setting names");
		u1.held = 1;
		setenv("RDMANY_UC_LOCK_DIR", b, 1);    /* (and not forgotten: this is the case) */
		tbu_touch(&u1, tbu_now());
		na = lk_names(a);
		nb = lk_names(b);
		if (na != 2 || nb || u1.lane_lost) {
			tbu_hold_put(-1, u1.devname);
			close(u1.lock_fd);
			lk_forget();
			unsetenv("RDMANY_UC_LOCK_DIR");
		}
		CHECK(na == 2 && nb == 0 && !u1.lane_lost, "the setting of the locks' folder changed after the open: after a look, %d lock files "
		      "in the folder they were made in (2 expected) and %d in the folder the setting names now (0 expected)", na, nb);
		snprintf(lane, sizeof(lane), "%s/rdmany-lane-%s-0.lock", a, u1.devname);
		CHECK(unlink(lane) == 0, "unlink");
		tbu_touch(&u1, tbu_now());
		rc = tbu_gate_take("keeptest", -1, 1, 0);
		if (!rc)
			tbu_gate_drop();
		snprintf(gate, sizeof(gate), "%s/%s", a, TBU_GATE_NAME);
		na = !access(lane, F_OK) + !access(gate, F_OK);
		tbu_hold_put(-1, u1.devname);
		close(u1.lock_fd);
		nb = lk_names(b);
		lk_forget();
		unsetenv("RDMANY_UC_LOCK_DIR");
		CHECK(rc == 0 && na == 2 && nb == 0 && lk_names(a) == 2, "after the change of the setting: the lane's lock removed and looked "
		      "at, the gate taken (%d), the holder file given up: %d of the lane's lock and the gate's file in the first folder, %d "
		      "names there at the end (2 expected: those two), %d in the second folder (0 expected)", rc, na, lk_names(a), nb);
	}

	/* 7. R12-1: the folder of a host's locks is kept by its descriptor for the life of the process. A program that
	 * closes that number (every descriptor above 2, a careless close) and gets it again for another folder must
	 * not move the gate there, unknown to every other process; and one that leaves the number closed must not
	 * lose the gate for good */
	{
		char a[300], b[300], gate[400];
		int kept, fd, in_a, in_b, rc2;

		clean_dir();
		snprintf(a, sizeof(a), "%s/locks-a", g_dir);
		snprintf(b, sizeof(b), "%s/locks-b", g_dir);
		CHECK(mkdir(a, 0700) == 0 && mkdir(b, 0700) == 0, "two folders");
		lk_forget();
		setenv("RDMANY_UC_LOCK_DIR", a, 1);
		rc = tbu_gate_take("keeptest", -1, 1, 0);
		if (!rc)
			tbu_gate_drop();
		kept = LK_KEPT_FD();
		if (rc == 0 && kept >= 0) {
			/* the program closes the number and opens another folder, which gets it */
			close(kept);
			fd = open(b, O_RDONLY | O_DIRECTORY);
			if (fd >= 0 && fd != kept) {
				dup2(fd, kept);
				close(fd);
			}
			snprintf(gate, sizeof(gate), "%s/%s", a, TBU_GATE_NAME);
			unlink(gate);
			rc = tbu_gate_take("keeptest", -1, 1, 0);
			if (!rc)
				tbu_gate_drop();
			in_a = !access(gate, F_OK);
			in_b = lk_names(b);
			close(kept);            /* the program's own descriptor of the other folder */
			/* and the number left closed */
			if (LK_KEPT_FD() >= 0 && LK_KEPT_FD() != kept)
				close(LK_KEPT_FD());
			rc2 = tbu_gate_take("keeptest", -1, 1, 0);
			if (!rc2)
				tbu_gate_drop();
		} else {
			in_a = in_b = rc2 = -1;
		}
		lk_forget();
		unsetenv("RDMANY_UC_LOCK_DIR");
		CHECK(from > 7 || kept < 0 || (rc == 0 && in_a == 1 && in_b == 0), "the kept descriptor of the locks' folder closed by the program and its "
		      "number given to another folder: the next take of the gate answered %d, and made the gate's file in the first "
		      "folder: %s, in the other folder: %d files (the gate moved there, unknown to every other process)", rc,
		      in_a == 1 ? "yes" : "no", in_b);
		CHECK(from > 7 || kept < 0 || rc2 == 0, "the kept descriptor of the locks' folder closed by the program and left closed: the next take "
		      "of the gate answered %d", rc2);
	}

	/* 8. the same under a live link, for every descriptor it keeps for a lock (the folder's, the lane's lock, the
	 * holder file): the program closes them and its own files get the numbers. The device stays open, with none of
	 * its locks. At its next look the link opens them again and takes its locks again: a second opener of the lane
	 * is refused, the holder file is locked by the holder, and the program's own files are left alone */
	{
		char trig[320], look[320];
		long locker = -1;
		int hfd, said;

		clean_dir();
		sim_env_set("24,28");
		snprintf(trig, sizeof(trig), "%s/close-your-locks", g_dir);
		snprintf(look, sizeof(look), "%s/are-your-files-open", g_dir);
		setenv("RDMANY_UC_TOUCH_MS", "200", 1);
		p = keep_child(gate_lane(1), err);
		unsetenv("RDMANY_UC_TOUCH_MS");
		usleep(300000);
		snprintf(pre, sizeof(pre), "%sucsim24-%ld.", TBU_HOLD_PRE, (long)p);
		CHECK(keep_find(pre, hold, sizeof(hold)), "the holder's file");
		close(open(trig, O_WRONLY | O_CREAT, 0600));
		usleep(100000);         /* the child has closed them */
		unlink(trig);
		usleep(700000);         /* and has looked at its files since */
		calls = ucdev_sim_calls();
		rc = rdmany_link_uc_sim.open(gate_lane(1), &x);
		calls = ucdev_sim_calls() - calls;
		if (!rc)
			x->ops->close(x);
		x = NULL;
		if (keep_find(pre, hold, sizeof(hold)) && (hfd = open(hold, O_RDONLY)) >= 0) {
			locker = tbu_lk_holder(hfd);
			close(hfd);
		}
		close(open(look, O_WRONLY | O_CREAT, 0600));
		(void)keep_wait(look, 0, 1000);
		said = keep_said(err, "closed by the program");
		if (from <= 8 && (rc != -EBUSY || calls || locker != (long)p)) {
			kill(p, SIGKILL);
			waitpid(p, &status, 0);
		}
		CHECK(from > 8 || (rc == -EBUSY && !calls), "the link's lock descriptors closed by the program under a live link: a second opener of the "
		      "lane got %d (0: it has the lane beside its holder), with %lu calls to the device", rc, calls);
		CHECK(from > 8 || locker == (long)p, "after that close, the holder's file is locked by process %ld (the holder is %ld; 0: by nobody)",
		      locker, (long)p);
		if (from <= 8 && (said < 2 || keep_said(err, "the program's own files are still open") != 1)) {
			kill(p, SIGKILL);
			waitpid(p, &status, 0);
		}
		CHECK(from > 8 || (said >= 2 && keep_said(err, "the program's own files are still open") == 1), "after that close: the link said %d times "
		      "that a descriptor of its was closed by the program (at least 2 expected), and the program's own files, which had "
		      "got the numbers, were %s", said, keep_said(err, "NOT ALL OPEN") ? "closed by the link" : "not reported open");

		/* 9. where the lock cannot be taken again, the link stops using the device: the program closes the
		 * descriptors, and another program takes the lane before the link's next look. The link's calls answer an
		 * error from then on (the child ends with 7), instead of going on beside the lane's new holder */
		close(open(trig, O_WRONLY | O_CREAT, 0600));
		usleep(100000);
		rc = rdmany_link_uc_sim.open(gate_lane(1), &x);         /* the lane is free: its lock went with the close */
		unlink(trig);
		status = 0;
		hfd = 0;        /* (here: whether the child ended by itself) */
		for (int i = 0; i < (rc == -EADDRINUSE ? 800 : 2000) && !(hfd = waitpid(p, &status, WNOHANG) != 0); i++)
			usleep(1000);
		if (!hfd) {
			kill(p, SIGKILL);
			waitpid(p, &status, 0);
			status = 0;
		}
		if (!rc)
			x->ops->close(x);
		x = NULL;
		/* (by datagrams to one address the other program cannot have the meeting's port, which the link still
		 * holds: it is refused, the lane is free again, and the link takes its lock again and goes on) */
		if (rc == -EADDRINUSE && g_udp)
			CHECK(!hfd && keep_said(err, "stops using the device") == 0, "by datagrams: the other program was refused the meeting's "
			      "port, and the link %s", hfd ? "ended all the same" : "said that it stops using the device");
		else
		CHECK(rc == 0 && WIFEXITED(status) && WEXITSTATUS(status) == 7 && keep_said(err, "stops using the device") >= 1, "the link's "
		      "lock descriptors closed by the program and its lane taken by another before its next look (that opener got %d): "
		      "the link %s (it said so %d times)", rc, WIFEXITED(status) && WEXITSTATUS(status) == 7 ? "stopped using the device" :
		      "went on using the device beside the lane's new holder", keep_said(err, "stops using the device"));
	}
	clean_dir();
}

/* An end that runs a cable over the rings says so on the meeting of the link over the device's own RDMA, by
 * datagrams on the cable's interface (rdmany_link_uc_other_open). Where it cannot speak there (the interface has no address:
 * a port left in the Thunderbolt Bridge, which is macOS's default), nothing is said on the cable and nothing is
 * lost: so nothing is printed either. Met on a Mac: "the meeting's group cannot be joined on en6" at every open of a
 * device over our extension's rings. A link of its own still says why its meeting cannot be had. */
static void t_ringsquiet(void)
{
	struct tbu_other *o = NULL;
	struct tbu u;
	struct stat st;
	char out[320];
	int keep, fd, rc, said_rings, said_link;

	snprintf(out, sizeof(out), "%s/rings-said.txt", g_dir);
	clean_dir();
	/* the rings' end, told an interface that cannot be had */
	fflush(stderr);
	keep = dup(2);
	fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	CHECK(keep >= 0 && fd >= 0, "a file for what is said");
	dup2(fd, 2);
	rc = rdmany_link_uc_other_open("sim:0000000024|0000000028", 28, 24, "udp:no-such-interface-0", NULL, "28 (rings)", &o);
	fflush(stderr);
	dup2(keep, 2);
	close(fd);
	said_rings = !stat(out, &st) ? (int)st.st_size : -1;
	if (!rc && o)
		rdmany_link_uc_other_close(o);
	/* a link's own end, the same interface */
	memset(&u, 0, sizeof(u));
	u.sock = u.icmp = u.lock_fd = u.lkdir = u.dirfd = -1;
	snprintf(u.l.spec, sizeof(u.l.spec), "24");
	snprintf(u.slot, sizeof(u.slot), "0");
	fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	dup2(fd, 2);
	(void)tbu_udp_open(&u, "no-such-interface-0");
	fflush(stderr);
	dup2(keep, 2);
	close(fd);
	close(keep);
	if (u.sock >= 0)
		close(u.sock);
	said_link = !stat(out, &st) ? (int)st.st_size : -1;
	unlink(out);
	CHECK(rc != 0 && said_rings == 0, "the rings' end, where it cannot speak on its interface: answered %d and printed %d bytes (a line "
	      "at every open of a device, for nothing that is wrong)", rc, said_rings);
	CHECK(said_link > 0, "a link whose meeting cannot be had on its interface said nothing");
}

/* R2-3: the lock of a lane of a host's device is a name in /tmp. A FIFO there does not hang the opener, a symbolic
 * link is not followed, a folder is refused, each with its line; a plain file that this process may not write
 * (another user's would be so) is locked all the same, and a second opener is told who holds the lane. */
static void t_lockfile(void)
{
	struct tbu u1, u2;
	char path[320], target[260];
	int status = 0, fd;
	pid_t child;

	memset(&u1, 0, sizeof(u1));
	u1.lock_fd = -1;
	snprintf(u1.devname, sizeof(u1.devname), "locktest%ld", (long)getpid());
	snprintf(u1.l.spec, sizeof(u1.l.spec), "locktest");
	u2 = u1;
	snprintf(path, sizeof(path), "/tmp/rdmany-lane-%s-0.lock", u1.devname);
	snprintf(target, sizeof(target), "%s/a-file-of-this-test", g_dir);
	clean_dir();
	unlink(path);
	/* a FIFO: the open must come back at once, refused (a child, so that a hang is seen and ended) */
	CHECK(mkfifo(path, 0444) == 0, "mkfifo");
	child = fork();
	if (child == 0) {
		alarm(3);
		_exit(tbu_lane_lock(&u1, -1, "0") < 0 ? 0 : 1);
	}
	waitpid(child, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a FIFO at the lock's name: the open %s", WIFSIGNALED(status) ? "hung (ended by "
	      "its alarm after 3 s)" : "took it for a lock");
	unlink(path);
	/* a symbolic link to a file of this user's: not followed, and the file is not touched */
	fd = open(target, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	CHECK(fd >= 0 && write(fd, "kept", 4) == 4 && close(fd) == 0, "a file");
	CHECK(symlink(target, path) == 0, "symlink");
	CHECK(tbu_lane_lock(&u1, -1, "0") < 0 && u1.lock_fd < 0, "a symbolic link at the lock's name was followed");
	{
		struct stat st;

		CHECK(stat(target, &st) == 0 && st.st_size == 4, "the file a symbolic link named was written (size %lld)", (long long)st.st_size);
	}
	unlink(path);
	/* a folder */
	CHECK(mkdir(path, 0755) == 0, "mkdir");
	CHECK(tbu_lane_lock(&u1, -1, "0") < 0 && u1.lock_fd < 0, "a folder at the lock's name was taken for a lock");
	rmdir(path);
	/* a plain file this process may not write: locked through a descriptor that cannot write it; a second opener
	 * is refused and told */
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0444);
	CHECK(fd >= 0 && write(fd, "77\n", 3) == 3 && close(fd) == 0, "a file of mode 0444");
	CHECK(tbu_lane_lock(&u1, -1, "0") == 0 && u1.lock_fd >= 0, "a plain file that cannot be written was not locked");
	CHECK(tbu_lane_lock(&u2, -1, "0") == -EBUSY, "a lane held was given again");
	if (u1.lock_fd >= 0)
		close(u1.lock_fd);
	u1.lock_fd = -1;
	chmod(path, 0600);
	unlink(path);
	/* nothing there: made, this process's number in it */
	CHECK(tbu_lane_lock(&u1, -1, "0") == 0, "the lock could not be made");
	{
		char who[24] = "";

		fd = open(path, O_RDONLY);
		CHECK(fd >= 0 && read(fd, who, sizeof(who) - 1) > 0 && atol(who) == (long)getpid(), "the lock does not hold its holder's number");
		if (fd >= 0)
			close(fd);
	}
	if (u1.lock_fd >= 0)
		close(u1.lock_fd);
	u1.lock_fd = -1;
	unlink(path);
	/* RDMANY_UC_LOCK_DIR: the locks in a folder of an administrator's choosing; one that is not a folder, or is a
	 * link to one, is refused */
	lk_forget();
	setenv("RDMANY_UC_LOCK_DIR", g_dir, 1);
	CHECK(tbu_lane_lock(&u1, -1, "0") == 0 && u1.lock_fd >= 0, "a lock in a folder named by RDMANY_UC_LOCK_DIR");
	snprintf(path, sizeof(path), "%s/rdmany-lane-%s-0.lock", g_dir, u1.devname);
	CHECK(access(path, F_OK) == 0, "the lock is not in the folder named");
	CHECK(tbu_lane_lock(&u2, -1, "0") == -EBUSY, "a lane held in the folder named was given again");
	if (u1.lock_fd >= 0)
		close(u1.lock_fd);
	u1.lock_fd = -1;
	snprintf(path, sizeof(path), "%s/a-link-to-the-folder", g_dir);
	CHECK(symlink(g_dir, path) == 0, "symlink");
	lk_forget();
	setenv("RDMANY_UC_LOCK_DIR", path, 1);
	CHECK(tbu_lane_lock(&u1, -1, "0") < 0 && u1.lock_fd < 0, "a link to a folder was taken for the folder of the locks");
	lk_forget();
	setenv("RDMANY_UC_LOCK_DIR", target, 1);
	CHECK(tbu_lane_lock(&u1, -1, "0") < 0 && u1.lock_fd < 0, "a file was taken for the folder of the locks");
	lk_forget();
	unsetenv("RDMANY_UC_LOCK_DIR");
}

/* L6: two lanes of one cable, each with its two ends, meeting by datagrams toward one address: each lane has a port
 * of its own, and both arm. */
static void t_lanes(void)
{
	struct rdmany_link_end *ax = NULL, *bx = NULL, *ay = NULL, *by = NULL;

	clean_dir();
	sim_env_set("24,28");
	CHECK(rdmany_link_uc_sim.open("24@x", &ax) == 0 && rdmany_link_uc_sim.open("28@x", &bx) == 0 && rdmany_link_uc_sim.open("24@y", &ay) == 0 &&
	      rdmany_link_uc_sim.open("28@y", &by) == 0, "two lanes, two ends each");
	if (ax && bx && ay && by) {
		uint64_t until = tbu_now() + 6000000000ull;

		while (tbu_now() < until && !(((struct tbu *)ax)->armed && ((struct tbu *)bx)->armed && ((struct tbu *)ay)->armed &&
					      ((struct tbu *)by)->armed)) {
			idle(ax, bx, 1);
			idle(ay, by, 1);
		}
		CHECK(((struct tbu *)ax)->armed && ((struct tbu *)bx)->armed, "lane x did not arm beside lane y");
		CHECK(((struct tbu *)ay)->armed && ((struct tbu *)by)->armed, "lane y did not arm beside lane x");
	}
	if (ax)
		ax->ops->close(ax);
	if (bx)
		bx->ops->close(bx);
	if (ay)
		ay->ops->close(ay);
	if (by)
		by->ops->close(by);
}

/* Two processes on a real cable (UCLINK_REAL with UCLINK_ROLE): "stay" holds the first end for `rounds` peers and says
 * when it is armed and when its peer left; "come" holds the second end once: it arms, sends 200 frames, closes (with
 * UCLINK_COME_MS=<ms> it first goes on sending for that long, to be stopped, continued or killed from outside). So a
 * peer that is a new process each time can be timed against an end that stays. */
/* The time of day, UTC, to the millisecond: for lines that are set beside what a person did to the cable. */
static const char *stamp(void)
{
	static char out[32];
	struct timespec ts;
	struct tm tm;

	clock_gettime(CLOCK_REALTIME, &ts);
	gmtime_r(&ts.tv_sec, &tm);
	snprintf(out, sizeof(out), "%02d:%02d:%02d.%03ld", tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000L);
	return out;
}

static int role_stay(int rounds)
{
	struct rdmany_link_end *a = NULL;
	struct tbu *ua;
	const uint8_t *data;
	uint32_t len;
	uint64_t t0 = tbu_now(), got = 0;

	if (open_a(&a))
		return 1;
	ua = (struct tbu *)a;
	for (int r = 0; r < rounds;) {
		int was = ua->armed, rc = a->ops->rx_next(a, &data, &len);

		if (rc < 0) {
			/* UCLINK_HOLD: this end lives through a loss (a cable pulled and put back), and says each one */
			if (!getenv("UCLINK_HOLD"))
				return 1;
			printf("stay %s: the link answered %d after %llu frames (losses said so far %u)\n", stamp(), rc, (unsigned long long)got,
			       ua->breaks);
			fflush(stdout);
			continue;
		}
		if (rc == 1)
			got++;
		if (getenv("UCLINK_TRACE")) {
			/* every change of what this end holds of the meeting, with the time since this process's start */
			static uint64_t t_start, seen[6];
			uint64_t cur[6] = { (uint64_t)ua->armed, ua->conn_session, ua->peer_have ? ua->peer_rec.session : 0,
					    ua->peer_have ? ua->peer_rec.conn_session : 0, (uint64_t)ua->pend, ua->gen };

			if (!t_start)
				t_start = tbu_now();
			if (memcmp(cur, seen, sizeof(cur))) {
				memcpy(seen, cur, sizeof(cur));
				printf("stay  %9.1f ms: armed %d, connected to %04x, holds %04x (which says it is connected to %04x; mine is "
				       "%04x), pending %d, queue pairs made %u, frames %llu\n", (tbu_now() - t_start) / 1e6, ua->armed,
				       (unsigned)(ua->conn_session & 0xffff), (unsigned)(cur[2] & 0xffff), (unsigned)(cur[3] & 0xffff),
				       (unsigned)(ua->session & 0xffff), ua->pend, ua->gen, (unsigned long long)got);
			}
		}
		if (!was && ua->armed)
			printf("stay%s%s: armed %.1f ms after the last event; this end has made %u queue pair(s)\n", getenv("UCLINK_HOLD") ? " " : "",
			       getenv("UCLINK_HOLD") ? stamp() : "", (tbu_now() - t0) / 1e6, ua->gen);
		if (was && !ua->armed) {
			printf("stay%s%s: the peer left; %llu frames received from it\n", getenv("UCLINK_HOLD") ? " " : "",
			       getenv("UCLINK_HOLD") ? stamp() : "", (unsigned long long)got);
			got = 0;
			t0 = tbu_now();
			r++;
		}
		/* no event for a minute (UCLINK_STAY_S: seconds; a far end that holds the link makes none) */
		if (tbu_now() - t0 > (getenv("UCLINK_STAY_S") ? strtoull(getenv("UCLINK_STAY_S"), NULL, 0) : 60ull) * 1000000000ull) {
			printf("stay: no event for the time given (%llu frames received from the present far end)\n", (unsigned long long)got);
			break;
		}
		fflush(stdout);
	}
	a->ops->close(a);
	return 0;
}

static int role_come(void)
{
	struct rdmany_link_end *b = NULL;
	uint64_t t0 = tbu_now(), sent = 0;
	uint8_t frame[256] = { 7 };
	const uint8_t *data;
	uint32_t len;

	if (open_b(&b))
		return 1;
	while (!((struct tbu *)b)->armed && tbu_now() - t0 < 30000000000ull)
		if (b->ops->rx_next(b, &data, &len) < 0)
			return 1;
	printf("come: %s %.1f ms after its open; this end has made %u queue pair(s)\n", ((struct tbu *)b)->armed ? "armed" : "NOT armed",
	       (tbu_now() - t0) / 1e6, ((struct tbu *)b)->gen);
	while (((struct tbu *)b)->armed && sent < 200) {
		if (!b->ops->tx_ctl(b, frame, sizeof(frame)))
			sent++;
		if (b->ops->rx_next(b, &data, &len) < 0)
			break;
	}
	if (getenv("UCLINK_COME_MS")) {
		/* stay a while, a frame every 200 us, so that whoever runs this can stop, continue or kill the process
		 * while the link carries frames; says what it sent when it is let finish */
		uint64_t until = tbu_now() + strtoull(getenv("UCLINK_COME_MS"), NULL, 0) * 1000000ull, next = tbu_now();

		printf("come: holding the link for %s ms, process %ld\n", getenv("UCLINK_COME_MS"), (long)getpid());
		fflush(stdout);
		if (getenv("UCLINK_HOLD")) {
			/* this end lives through a loss (a cable pulled and put back): it says each change of "armed", each
			 * loss told, and goes on sending when it can */
			struct tbu *ub = (struct tbu *)b;
			int was = ub->armed, rc;

			while (tbu_now() < until) {
				if (tbu_now() >= next) {
					if (!(rc = b->ops->tx_ctl(b, frame, sizeof(frame))))
						sent++;
					else if (rc != -EAGAIN)
						printf("come %s: a send answered %d after %llu frames (losses said so far %u)\n", stamp(), rc,
						       (unsigned long long)sent, ub->breaks);
					next = tbu_now() + 200000ull;
				}
				if ((rc = b->ops->rx_next(b, &data, &len)) < 0)
					printf("come %s: the link answered %d after %llu frames (losses said so far %u)\n", stamp(), rc,
					       (unsigned long long)sent, ub->breaks);
				if (was != ub->armed) {
					was = ub->armed;
					printf("come %s: %s after %llu frames; queue pairs made %u\n", stamp(), was ? "ARMED again" : "no longer armed",
					       (unsigned long long)sent, ub->gen);
				}
				fflush(stdout);
			}
		} else {
			while (((struct tbu *)b)->armed && tbu_now() < until) {
				if (tbu_now() >= next && !b->ops->tx_ctl(b, frame, sizeof(frame))) {
					sent++;
					next += 200000ull;
				}
				if (b->ops->rx_next(b, &data, &len) < 0)
					break;
			}
			if (!((struct tbu *)b)->armed)
				printf("come: the link was no longer armed after %llu frames\n", (unsigned long long)sent);
		}
	}
	t0 = tbu_now();
	b->ops->close(b);
	printf("come: %llu frames sent; the close took %.1f ms\n", (unsigned long long)sent, (tbu_now() - t0) / 1e6);
	return 0;
}

/* Can a datagram socket be had on the IPv6 loopback address? */
static int have_loopback6(void)
{
	struct sockaddr_in6 me;
	int fd = socket(AF_INET6, SOCK_DGRAM, 0), ok;

	if (fd < 0)
		return 0;
	memset(&me, 0, sizeof(me));
	me.sin6_family = AF_INET6;
	me.sin6_addr = in6addr_loopback;
	ok = !bind(fd, (struct sockaddr *)&me, sizeof(me));
	close(fd);
	return ok;
}

int main(int argc, char **argv)
{
	/* files: the tests that write a record by hand, or tell a dead writer by its process id, are of the meeting
	 * by files alone */
	static const struct { const char *name; void (*fn)(void); int files; } tests[] = {
		{ "order", t_order, 0 }, { "outrun", t_outrun, 0 }, { "restart", t_restart, 0 }, { "raw", t_raw, 0 },
		{ "other-link", t_other, 2 },
		{ "no-route", t_no_route, 1 }, { "refusals", t_refusals, 1 }, { "killed", t_killed, 1 }, { "keyed", t_keyed, 1 },
		/* the reader's findings: 3: of the simulated device, by datagrams alone */
		{ "stranger", t_stranger, 3 }, { "replay", t_replay, 2 }, { "afterbye", t_afterbye, 2 }, { "inherit", t_inherit, 2 },
		{ "no-qp", t_no_qp, 2 }, { "lanes", t_lanes, 3 }, { "gap", t_gap, 1 },
		/* the reader's second round */
		{ "samegen", t_samegen, 3 }, { "stallgap", t_stallgap, 3 }, { "lockfile", t_lockfile, 2 },
		/* its third */
		{ "bound", t_bound, 3 },
		/* an end that may not speak first on the local network */
		{ "far", t_far, 2 },
		/* one opener of a device at a time, none beside a holder that is dying */
		{ "gate", t_gate, 2 },
		/* the gate's file and a lane's lock made by two processes at the same instant */
		{ "gatemake", t_gatemake, 2 },
		/* a holder that lives for days renews its lock files, and makes again what was removed under it */
		{ "keepfiles", t_keepfiles, 2 },
		/* the rings' end of a meeting says nothing where it cannot speak */
		{ "ringsquiet", t_ringsquiet, 2 },
	};
	const char *base = getenv("RDMANY_TEST_DIR"), *meet = getenv("RDMANY_UC_MEET"), *real = getenv("UCLINK_REAL");
	int all = 0, udp = meet && !strncmp(meet, "udp:", 4);

	g_udp = udp;

	if (real && *real) {
		const char *comma = strchr(real, ',');

		if (!comma || comma == real || !comma[1] || (size_t)(comma - real) >= sizeof(g_sa) || strlen(comma + 1) >= sizeof(g_sb)) {
			fprintf(stderr, "test_uclink: UCLINK_REAL is <spec of one end>,<spec of the other>\n");
			return 2;
		}
		memcpy(g_sa, real, (size_t)(comma - real));
		g_sa[comma - real] = 0;
		snprintf(g_sb, sizeof(g_sb), "%s", comma + 1);
		g_ops = &rdmany_link_uc;
		g_real = 1;
		if ((meet = getenv("UCLINK_ROLE")) && *meet)
			return !strcmp(meet, "come") ? role_come() : role_stay(argc > 1 ? atoi(argv[1]) : 5);
	}

	/* the pending time of a meeting by datagrams with no key (seconds by default) is shortened for these runs, so
	 * that the scenarios of a far end that really left need not wait it out; stallgap puts the default back */
	if (!getenv("RDMANY_UC_PEND_MS"))
		setenv("RDMANY_UC_PEND_MS", "300", 1);
	if (udp && !getenv("RDMANY_UC_MEET_PORT")) {
		/* ports of this run's own, so that two runs on one host do not meet each other's ends; below 32768, the
		 * first of Linux's ephemeral ports (macOS's start at 49152), as tests/rdmany/engine/run.sh draws them */
		char port[16];

		snprintf(port, sizeof(port), "%u", 20000u + (unsigned)(getpid() % 24) * 512u);
		setenv("RDMANY_UC_MEET_PORT", port, 1);
	}
	if (udp && !strcmp(meet, "udp:=::1") && !have_loopback6()) {
		printf("test_uclink: skipped (the meeting by datagrams over ::1: this host has no IPv6 loopback address)\n");
		return 0;
	}

	if (argc > 1 && argv[1][0] == '/') {
		snprintf(g_dir, sizeof(g_dir), "%s", argv[1]);
	} else {
		/* a folder of this run's own making, with a name nobody can have made first (the base may be shared) */
		if (!(base && *base))
			base = access("/dev/shm", W_OK) ? "/tmp" : "/dev/shm";
		snprintf(g_dir, sizeof(g_dir), "%s/rdmany-uclink-XXXXXX", base);
		if (!mkdtemp(g_dir)) {
			perror("test_uclink: mkdtemp");
			return 2;
		}
	}
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		uint64_t t0 = tbu_now();
		int before = g_fail;

		/* files 1: of the meeting by files and of the simulated device; 2: of the simulated device, either meeting */
		if ((udp && tests[i].files == 1) || (!udp && tests[i].files == 3) || (g_real && tests[i].files)) {
			printf("uclink %-10s skipped (%s)\n", tests[i].name, g_real ? "of the simulated device" :
			       udp ? "of the meeting by files" : "of the meeting by datagrams");
			continue;
		}
		tests[i].fn();
		printf("uclink %-10s %s (%llu ms)\n", tests[i].name, g_fail == before ? "ok" : "FAILED", (unsigned long long)((tbu_now() - t0) / 1000000ull));
		fflush(stdout);
		all |= g_fail != before;
	}
	clean_dir();
	rmdir(g_dir);
	printf(all ? "test_uclink: FAILED\n" : "test_uclink: all ok\n");
	return all;
}
