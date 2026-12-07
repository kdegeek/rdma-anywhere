// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * test_adoptwait - the Linux link's claim against the module, which clears a lane at its adoption: it refuses
 * to hand a kept or parked lane over while transmit descriptors of its previous owner are pending (EAGAIN). Those
 * leave when the peer's next process opens its end, which may wait for this process first, so the link must not wait
 * for them inside its open: it opens without its lane (the queue pair comes up), sends nothing and hands out nothing
 * meanwhile, makes the claim again every 2 ms at its calls, takes the lane once the claim is answered with it, and is
 * given up (x->dead; -ENOLINK, link.h: it never carried a frame) if that has not happened within
 * RDMANY_TB_ADOPT_WAIT_MS (5 s by default; 0: the open fails at once, EBUSY); calls after that answer -ENOLINK or
 * nothing, its rings and buffers never mapped. A link that waited inside its open would meet an order deadlock with the stock reliable
 * ping-pong (tests/phy/thunderbolt/linux/run.sh runs that order end to end over the emulated module: adopt-late-peer).
 *
 * tb_link_linux.c is included whole, with RDMANY_TB_RC, and its open and calls are driven over a fake command (no
 * device, no kernel module). The fake answers a claim, after the refusals asked, with a page size that is not the
 * system's: the lane is then not usable, and the link stops right after the claim (the open fails ENODEV, a link that
 * waited is given up), so that this says "the claim was answered with the lane".
 */
#include <sys/wait.h>

#include "tb_link_linux.c"

#include <stdarg.h>

static int g_claims;		/* claims seen */
static int g_refuse;		/* claims to refuse with EAGAIN before one succeeds; -1: for ever */
static int g_busy;		/* refuse every claim with EBUSY */
static int g_busy_after;	/* refuse with EBUSY from this claim on (1: the first); 0: never */
static int g_releases;		/* RELEASE commands seen */
static int g_others;		/* any other command */

static int fake_cmd(void *ctx, const void *in, size_t inlen, void *out, size_t outlen)
{
	const struct rdmany_tb_cmd_hdr *h = in;
	struct rdmany_tb_lane_info *info = out;

	(void)ctx;
	(void)inlen;
	if (h->cmd == RDMANY_TB_CMD_RELEASE) {
		g_releases++;
		return 0;
	}
	if (h->cmd != RDMANY_TB_CMD_CLAIM) {
		g_others++;
		return -EOPNOTSUPP;
	}
	g_claims++;
	if (g_busy || (g_busy_after && g_claims >= g_busy_after))
		return -EBUSY;
	if (g_refuse) {
		if (g_refuse > 0)
			g_refuse--;
		return -EAGAIN;
	}
	memset(out, 0, outlen);
	info->lane = 7;
	info->page_size = 1;
	return 0;
}

static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int fails;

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

/* a line, pre and the message, written whole on standard output, after what is buffered there */
static void __attribute__((format(printf, 2, 3))) fline_say(const char *pre, const char *fmt, ...)
{
	char b[FLINE_MAX];
	va_list ap;
	size_t n;
	int k = snprintf(b, sizeof(b), "%s", pre);

	n = k > 0 ? (size_t)k : 0;
	if (n < sizeof(b)) {
		va_start(ap, fmt);
		k = vsnprintf(b + n, sizeof(b) - n, fmt, ap);
		va_end(ap);
		n += k > 0 ? (size_t)k : 0;
	}
	fflush(stdout);
	fline_put(fileno(stdout), b, sizeof(b), n);
}

#define CHECK(c, ...) do { if (!(c)) { fails++; fline_say("FAIL: ", __VA_ARGS__); } \
	else { fline_say("ok:   ", __VA_ARGS__); } } while (0)

static struct rdmany_link_tb_linux_dev g_rc;

/* An open over the fake device: its result and how long it took; *out the link when the open succeeded. */
static int open_link(int refuse, int busy, int busy_after, const char *wait_ms, struct tbx **out, double *ms)
{
	struct tbx *x = calloc(1, sizeof(*x));
	char spec[48];
	double t0;
	int ret;

	*out = NULL;
	if (!x)
		return -ENOMEM;
	memset(&g_rc, 0, sizeof(g_rc));
	g_rc.cmd = fake_cmd;
	g_rc.send_first = 1;
	snprintf(g_rc.name, sizeof(g_rc.name), "fake0");
	snprintf(spec, sizeof(spec), "rc:%llx", (unsigned long long)(uintptr_t)&g_rc);
	snprintf(x->l.spec, sizeof(x->l.spec), "%s", spec);
	x->l.ops = &rdmany_link_tb_linux;
	if (wait_ms)
		setenv("RDMANY_TB_ADOPT_WAIT_MS", wait_ms, 1);
	else
		unsetenv("RDMANY_TB_ADOPT_WAIT_MS");
	g_claims = g_releases = g_others = 0;
	g_refuse = refuse;
	g_busy = busy;
	g_busy_after = busy_after;
	t0 = now_ms();
	ret = tbx_rc_open(x, spec);
	*ms = now_ms() - t0;
	if (ret) {
		tbx_close(&x->l);
		return ret;
	}
	*out = x;
	return 0;
}

/* The link's calls while it has no lane, until rx_next says something else than "nothing now" or `limit_ms` passes:
 * that answer; *ms the time it took; *calm 1 when every other call answered as the link must in the state it is in
 * once the call has returned. Any of these calls may be the one that makes the claim again (at the 2 ms point), and it
 * answers as the state it leaves: still waiting (no space, EAGAIN, nothing pending), or given up (no space, -ENOLINK,
 * cannot tell). The fake's lane is never usable, so none of them can find the lane had. */
static int drive(struct tbx *x, double limit_ms, double *ms, int *calm)
{
	double t0 = now_ms();
	int rc = 0;

	*calm = 1;
	for (;;) {
		const uint8_t *d = NULL;
		uint32_t len = 0;
		uint64_t left = 1;
		uint32_t pending = 1;
		uint8_t frame[64] = { 0 };
		size_t cap = 0;

		rc = rdmany_link_tb_linux.rx_next(&x->l, &d, &len);
		if (rc != 0 || now_ms() - t0 > limit_ms)
			break;
		if (x->pending) {
			int c, t;

			if (rdmany_link_tb_linux.tx_get(&x->l, &cap) != NULL || !x->pending)
				*calm = 0;
			c = rdmany_link_tb_linux.tx_ctl(&x->l, frame, sizeof(frame));
			if (!(x->pending == 1 ? c == -EAGAIN : x->pending == 2 && x->dead && c == -ENOLINK))
				*calm = 0;
			t = rdmany_link_tb_linux.tx_state(&x->l, &left, &pending);
			if (!(x->pending == 1 ? t == 0 && !left && !pending : x->pending == 2 && t == -1))
				*calm = 0;
		}
		nanosleep(&(struct timespec){ 0, 200000 }, NULL);
	}
	*ms = now_ms() - t0;
	return rc;
}

/*
 * A link given up past the bound never had its lane: its buffers and rings are not mapped. A user that calls it again
 * (a stripe's hello copies and probes on a lane the peer has not heard, which do not look at the lane's error, or the
 * stripe before it has let the lane go) must not fault and must make no claim: no space, an error, or "cannot tell".
 * The answers are -ENOLINK (link.h) where `contract` is set. Each call in a child, so that a fault is reported, not
 * fatal.
 */
static void given_up_calls(int contract)
{
	struct tbx *x;
	double ms, dms;
	int ret, calm;

	ret = open_link(-1, 0, 0, "40", &x, &ms);
	if (!x)
		return;
	ret = drive(x, 2000.0, &dms, &calm);
	CHECK(ret < 0 && x->dead, "past the bound, the link is given up (%d)", ret);
	int claims = g_claims;
	for (int which = 0; which < 4; which++) {
		static const char *const name[] = { "tx_ctl", "tx_get", "rx_next", "tx_state" };
		pid_t pid;
		int st = 0;

		fflush(stdout);
		pid = fork();
		if (pid == 0) {
			uint8_t frame[64] = { 0 };
			const uint8_t *d = NULL;
			size_t cap = 0;
			uint64_t left;
			uint32_t len, pend;
			int c = 0, ok;

			if (which == 0)
				ok = (c = rdmany_link_tb_linux.tx_ctl(&x->l, frame, sizeof(frame))) < 0 && c != -EAGAIN;
			else if (which == 1)
				ok = rdmany_link_tb_linux.tx_get(&x->l, &cap) == NULL;
			else if (which == 2)
				ok = (c = rdmany_link_tb_linux.rx_next(&x->l, &d, &len)) < 0;
			else
				ok = rdmany_link_tb_linux.tx_state(&x->l, &left, &pend) == -1;
			_exit(!ok || g_claims != claims ? 1 : contract && (which == 0 || which == 2) && c != -ENOLINK ? 2 : 0);
		}
		waitpid(pid, &st, 0);
		CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "%s after the link was given up past the bound: %s", name[which],
		      WIFSIGNALED(st) ? strsignal(WTERMSIG(st)) : WEXITSTATUS(st) == 2 ? "an error other than -ENOLINK" :
		      WEXITSTATUS(st) ? "not refused (no space, an error, cannot tell), or a claim made" :
		      contract ? "refused (-ENOLINK, no space, cannot tell), no claim made" :
		      "refused (no space, an error, cannot tell), no claim made");
	}
	tbx_close(&x->l);
}

/* "test_adoptwait given-up": that check alone, without the answers' code (-ENOLINK): a link that faults after it was
 * given up fails it for that reason only. */
int main(int argc, char **argv)
{
	struct tbx *x;
	double ms, dms;
	int ret, calm;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc == 2 && !strcmp(argv[1], "given-up")) {
		given_up_calls(0);
		printf("%s\n", fails ? "test_adoptwait given-up: FAILED" : "test_adoptwait given-up: all passed");
		return fails ? 1 : 0;
	}
	ret = open_link(0, 0, 0, NULL, &x, &ms);
	CHECK(ret == -ENODEV && g_claims == 1, "a claim that succeeds at once is made once, and its lane taken at the open "
	      "(%d, %d claims)", ret, g_claims);

	ret = open_link(3, 0, 0, NULL, &x, &ms);
	CHECK(ret == 0 && x && x->pending && g_claims == 1 && ms < 100.0, "the previous owner's frames pending: the open "
	      "returns at once without its lane, the claim made once (%d, %d claims, %.1f ms)", ret, g_claims, ms);
	if (x) {
		CHECK(x->l.rx_window > 0 && (x->l.caps & RDMANY_LINK_CAP_R2) && x->l.speed == 4, "a link without its lane says its "
		      "window (%u frames) and capabilities (0x%x) from the claim's geometry", x->l.rx_window, x->l.caps);
		ret = drive(x, 2000.0, &dms, &calm);
		CHECK(calm, "while it has no lane: no space for a burst, a frame refused for now (EAGAIN), nothing pending");
		CHECK(ret == -ENOLINK && g_claims == 4 && x->dead && x->pending == 2 && dms >= 5.0,
		      "three refusals, then the lane: claimed on the fourth try at the link's calls, every 2 ms (%d, %d claims, "
		      "%.1f ms); a lane that cannot be used gives the link up", ret, g_claims, dms);
		tbx_close(&x->l);
		CHECK(g_releases == 1, "the lane the claim gave is released at the close (%d)", g_releases);
	}

	ret = open_link(-1, 0, 0, "40", &x, &ms);
	CHECK(ret == 0 && x && ms < 100.0, "frames that never leave: the open returns at once (%d, %.1f ms)", ret, ms);
	if (x) {
		ret = drive(x, 2000.0, &dms, &calm);
		CHECK(calm && ret == -ENOLINK && x->dead && x->pending == 2 && g_claims >= 2 && g_claims <= 30 && dms >= 38.0 &&
		      dms < 1000.0,
		      "and the link is given up once RDMANY_TB_ADOPT_WAIT_MS=40 has passed (%d, %d claims, %.1f ms)", ret,
		      g_claims, dms);
		tbx_close(&x->l);
		CHECK(g_releases == 0 && g_others == 0, "a link that never had its lane releases nothing at its close (%d "
		      "releases, %d other commands)", g_releases, g_others);
	}

	ret = open_link(-1, 0, 0, "0", &x, &ms);
	CHECK(ret == -EBUSY && g_claims == 1, "RDMANY_TB_ADOPT_WAIT_MS=0: the open fails at once, no second claim (%d, %d "
	      "claims)", ret, g_claims);

	ret = open_link(0, 1, 0, NULL, &x, &ms);
	CHECK(ret == -EBUSY && g_claims == 1, "a lane held by another process (EBUSY) is not claimed again (%d, %d claims)",
	      ret, g_claims);

	ret = open_link(-1, 0, 3, NULL, &x, &ms);
	CHECK(ret == 0 && x, "the previous owner's frames pending, then the hops taken by another process (%d)", ret);
	if (x) {
		ret = drive(x, 2000.0, &dms, &calm);
		CHECK(calm && ret == -ENOLINK && x->dead && g_claims == 3, "the claim answered EBUSY while it waited gives the link "
		      "up at once (%d, %d claims, %.1f ms)", ret, g_claims, dms);
		tbx_close(&x->l);
	}

	ret = open_link(-1, 0, 0, NULL, &x, &ms);
	if (x) {
		tbx_close(&x->l);
		CHECK(g_releases == 0 && g_others == 0 && g_claims == 1, "a link closed while it waits for its lane: nothing "
		      "released, nothing else asked (%d claims)", g_claims);
	}

	given_up_calls(1);

	printf("%s\n", fails ? "test_adoptwait: FAILED" : "test_adoptwait: all passed");
	return fails ? 1 : 0;
}
