// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * test_busyline - the line of a claim the module refuses with EBUSY (tb_link_linux.c, "a claim refused because the
 * cable is taken"): from the device's lanes attribute, who holds the cable, or what an earlier process left in the
 * way, and today's line where the attribute explains nothing.
 *
 * tb_link_linux.c is included whole, with RDMANY_TB_RC and the suite's switches (RDMANY_TESTING), as
 * test_adoptwait.c does; the claim goes to a fake command that refuses it with EBUSY, and the attribute is a file
 * this program writes (RDMANY_TEST_BUSY_LANES), with texts as the module writes them (rdmany_tb/ibdev.c,
 * lanes_show). First the parser on those texts, then the open's line on standard error.
 *
 *   test_busyline           every case; exit 1 if one failed
 *   test_busyline --old     RDMANY_TEST_BUSY_OLD=1, today's line: "owner-named" must fail, for its reason
 */
#include <sys/wait.h>

#include "tb_link_linux.c"

#include <stdarg.h>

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

/* a FAIL line, "  [busy] FAIL case: " and the message, written whole on standard output, after what is buffered
 * there */
static void __attribute__((format(printf, 2, 3))) fline_check(const char *what, const char *fmt, ...)
{
	char b[FLINE_MAX];
	va_list ap;
	size_t n;
	int k = snprintf(b, sizeof(b), "  [busy] FAIL %s: ", what);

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

#define CHECK(c, what, ...) do { if (!(c)) { fails++; fline_check(what, __VA_ARGS__); } \
	else { printf("ok:   %s\n", what); } } while (0)

static int fake_cmd(void *ctx, const void *in, size_t inlen, void *out, size_t outlen)
{
	const struct rdmany_tb_cmd_hdr *h = in;

	(void)ctx;
	(void)inlen;
	(void)out;
	(void)outlen;
	return h->cmd == RDMANY_TB_CMD_CLAIM ? -EBUSY : h->cmd == RDMANY_TB_CMD_RELEASE ? 0 : -EOPNOTSUPP;
}

/* lanes texts as the module writes them, one lane a line */
#define L_OWNED   "lane 7 hops 10/10 rings 1/1 size 256 state running tx_pending 0 sunk 0 orphans 0 owner ibv_rc_pingpong[4242] level 0\n"
#define L_OWNED11 "lane 8 hops 11/11 rings 2/2 size 256 state running tx_pending 0 sunk 0 orphans 0 owner ibv_rc_pingpong[4242] level 0\n"
#define L_OTHER11 "lane 9 hops 11/11 rings 2/2 size 256 state running tx_pending 0 sunk 0 orphans 0 owner rdmany_perf[77] level 1\n"
#define L_ODDNAME "lane 7 hops 10/10 rings 1/1 size 256 state running (peer lost) tx_pending 0 sunk 0 orphans 0 owner my [x] tool[31337] level 2 lost\n"
#define L_PENDING "lane 3 hops 10/10 rings 1/1 size 256 state parked tx_pending 5 sunk 0 orphans 0 owner none\n"
#define L_KEPT512 "lane 4 hops 10/10 rings 1/1 size 512 state parked tx_pending 0 sunk 12 orphans 0 owner none\n"
#define L_SAME    "lane 4 hops 10/10 rings 1/1 size 256 state parked (peer lost) tx_pending 0 sunk 12 orphans 0 owner none lost peer_gone_ms 900\n"
#define L_FAR     "lane 5 hops 12/12 rings 3/3 size 256 state running tx_pending 0 sunk 0 orphans 0 owner rdmany_devtest[99] level 0\n"

static void parse_cases(void)
{
	struct tbx_busy b;

	tbx_busy_parse(L_OWNED, 10, 10, 256, &b);
	CHECK(b.owners == 1 && !strcmp(b.owner_text, "ibv_rc_pingpong, pid 4242") && !b.pending && !b.kept,
	      "parse: one owner on the claim's hops", "%u owners: \"%s\"", b.owners, b.owner_text);
	tbx_busy_parse(L_OWNED L_OWNED11, 10, 11, 256, &b);
	CHECK(b.owners == 1 && !strcmp(b.owner_text, "ibv_rc_pingpong, pid 4242"),
	      "parse: a process with two lanes in the way is named once", "%u owners: \"%s\"", b.owners, b.owner_text);
	tbx_busy_parse(L_OWNED L_OTHER11, 10, 11, 256, &b);
	CHECK(b.owners == 2 && !strcmp(b.owner_text, "ibv_rc_pingpong, pid 4242; rdmany_perf, pid 77"),
	      "parse: two owners in the way, each once", "%u owners: \"%s\"", b.owners, b.owner_text);
	tbx_busy_parse(L_ODDNAME, 10, 10, 256, &b);
	CHECK(b.owners == 1 && !strcmp(b.owner_text, "my [x] tool, pid 31337"),
	      "parse: a program's name with spaces and brackets, a lost peer", "%u owners: \"%s\"", b.owners, b.owner_text);
	tbx_busy_parse(L_PENDING, 10, 10, 256, &b);
	CHECK(!b.owners && b.pending && !b.kept, "parse: no owner, a parked lane with frames pending",
	      "owners %u pending %d kept %d", b.owners, b.pending, b.kept);
	tbx_busy_parse(L_KEPT512, 10, 10, 256, &b);
	CHECK(!b.owners && !b.pending && b.kept && b.kept_out == 10 && b.kept_in == 10 && b.kept_size == 512,
	      "parse: no owner, a lane kept under another ring size", "kept %d %u/%u size %u", b.kept, b.kept_out,
	      b.kept_in, b.kept_size);
	tbx_busy_parse(L_KEPT512, 10, 11, 512, &b);
	CHECK(b.kept && b.kept_out == 10 && b.kept_in == 10, "parse: no owner, a lane kept for other wire hops",
	      "kept %d %u/%u", b.kept, b.kept_out, b.kept_in);
	tbx_busy_parse(L_SAME, 10, 10, 256, &b);
	CHECK(!b.owners && !b.pending && !b.kept, "parse: no owner, the same geometry (its peer lost): nothing said",
	      "owners %u pending %d kept %d", b.owners, b.pending, b.kept);
	tbx_busy_parse(L_FAR, 10, 10, 256, &b);
	CHECK(!b.owners && !b.pending && !b.kept, "parse: an owner on other wire hops is not in the way",
	      "owners %u \"%s\"", b.owners, b.owner_text);
	tbx_busy_parse("", 10, 10, 256, &b);
	CHECK(!b.owners && !b.pending && !b.kept, "parse: no lane", "owners %u", b.owners);
}

/* An open over the fake device with the lanes text (NULL: an attribute that cannot be read): its result, and what it
 * wrote on standard error into `err`. */
static int open_busy(const char *lanes, char *err, size_t len)
{
	char path[] = "/tmp/rdmany-busy-lanes-XXXXXX", errpath[] = "/tmp/rdmany-busy-err-XXXXXX", spec[48];
	struct rdmany_link_tb_linux_dev rc;
	struct tbx *x = calloc(1, sizeof(*x));
	int fd, efd, saved, ret;
	ssize_t got;

	if (!x)
		return -ENOMEM;
	fd = mkstemp(path);
	if (fd < 0)
		return -errno;
	if (lanes) {
		if (write(fd, lanes, strlen(lanes)) != (ssize_t)strlen(lanes))
			return -EIO;
		setenv("RDMANY_TEST_BUSY_LANES", path, 1);
	} else {
		setenv("RDMANY_TEST_BUSY_LANES", "/nonexistent/rdmany-busy-lanes", 1);
	}
	close(fd);
	memset(&rc, 0, sizeof(rc));
	rc.cmd = fake_cmd;
	rc.send_first = 1;
	snprintf(rc.name, sizeof(rc.name), "rdmanys0");
	snprintf(spec, sizeof(spec), "rc:%llx", (unsigned long long)(uintptr_t)&rc);
	snprintf(x->l.spec, sizeof(x->l.spec), "%s", spec);
	x->l.ops = &rdmany_link_tb_linux;
	setenv("RDMANY_TB_ADOPT_WAIT_MS", "0", 1);
	efd = mkstemp(errpath);
	if (efd < 0)
		return -errno;
	unlink(errpath);
	fflush(stderr);
	saved = dup(2);
	dup2(efd, 2);
	ret = tbx_rc_open(x, spec);
	fflush(stderr);
	dup2(saved, 2);
	close(saved);
	got = pread(efd, err, len - 1, 0);
	err[got > 0 ? got : 0] = 0;
	close(efd);
	unlink(path);
	if (ret)
		tbx_close(&x->l);
	else
		free(x);
	return ret;
}

static void open_cases(void)
{
	char err[4096];
	int ret;

	ret = open_busy(L_OWNED, err, sizeof(err));
	CHECK(ret == -EBUSY && strstr(err, "rdmany: rdmanys0: the cable is held by another process (ibv_rc_pingpong, pid "
				      "4242); this release allows one process per cable: end that process, or use another "
				      "cable\n") && !strstr(err, "claim of a lane"),
	      "owner-named", "the refusal does not name the holder (status %d): %s", ret, err);
	ret = open_busy(NULL, err, sizeof(err));
	CHECK(ret == -EBUSY && strstr(err, "rdmany: rdmanys0: the cable is held by another process; this release allows "
				      "one process per cable: end that process, or use another cable\n"),
	      "unreadable", "the attribute unreadable: not the sentence without the owners (status %d): %s", ret, err);
	ret = open_busy(L_PENDING, err, sizeof(err));
	CHECK(ret == -EBUSY && strstr(err, "rdmany: rdmanys0: a lane left by an earlier process still holds frames for "
				      "the peer; it is freed when the peer's next process opens its end of the cable, or root "
				      "can tear it down (docs/troubleshooting.md)\n"),
	      "pending", "a parked lane with frames pending: not its sentence (status %d): %s", ret, err);
	ret = open_busy(L_KEPT512, err, sizeof(err));
	CHECK(ret == -EBUSY && strstr(err, "rdmany: rdmanys0: a lane an earlier process left, kept for wire hops 10 out "
				      "10 in with 512 descriptors per ring, is in the way of this one's (10 out 10 in, 256): "
				      "wait for it to be freed, or root can tear it down (docs/troubleshooting.md)\n"),
	      "kept", "a lane kept under another geometry: not its sentence (status %d): %s", ret, err);
	ret = open_busy(L_SAME, err, sizeof(err));
	CHECK(ret == -EBUSY && strstr(err, ": claim of a lane on rdmanys0, wire hops 10 out 10 in: Device or resource busy\n")
	      && !strstr(err, "another process"),
	      "nothing-explains", "the attribute explains nothing: not today's line (status %d): %s", ret, err);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--old"))
		setenv("RDMANY_TEST_BUSY_OLD", "1", 1);
	parse_cases();
	open_cases();
	printf("%s\n", fails ? "FAILED" : "ALL OK");
	return fails ? 1 : 0;
}
