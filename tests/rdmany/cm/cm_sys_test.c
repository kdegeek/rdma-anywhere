// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * cm_sys_test.c - the connection manager's seam under libibverbs (rdmany/cm/rcm_sys_rdmacore.c), with no device:
 * devices whose `position` file is in a directory of the test's, as libibverbs reads a device's attribute.
 *
 * Checks that a device without the file is not the project's (so the manager never opens another vendor's device:
 * the protection review's F8), and that the file gives the cable's key and this end, as the join and the LID do.
 * Built and run by rdma-core/linux/build-rdmacm.sh. Exit 0 when every check passes.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <infiniband/verbs.h>

#include "rcm_sys.h"

static int g_checks, g_failed;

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

#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_failed++; fline_check(__FILE__, __LINE__, #cond, \
	__VA_ARGS__); } } while (0)

static void device(struct ibv_device *d, const char *dir, const char *position)
{
	char path[512];
	FILE *f;

	memset(d, 0, sizeof(*d));
	snprintf(d->ibdev_path, sizeof(d->ibdev_path), "%s", dir);
	mkdir(dir, 0700);
	snprintf(path, sizeof(path), "%s/position", dir);
	unlink(path);
	if (!position)
		return;
	f = fopen(path, "w");
	if (!f) {
		perror(path);
		exit(2);
	}
	fprintf(f, "%s\n", position);
	fclose(f);
}

/* rcm_sys_ours(d), and what it wrote to stderr meanwhile in said */
static int said_by(struct ibv_device *d, char *said, size_t len)
{
	int p[2], saved, ours;
	ssize_t n;

	fflush(stderr);
	if (pipe(p) || (saved = dup(2)) < 0 || dup2(p[1], 2) != 2) {
		perror("stderr to a pipe");
		exit(2);
	}
	close(p[1]);
	ours = rcm_sys_ours(d);
	fflush(stderr);
	dup2(saved, 2);
	close(saved);
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	n = read(p[0], said, len - 1);
	close(p[0]);
	said[n > 0 ? n : 0] = '\0';
	fputs(said, stderr);
	return ours;
}

int main(void)
{
	char base[] = "/tmp/cm-sys-test-XXXXXX", dir[600];
	static const char *const lo = "38383838-3838-3838-3838-383838383838", *const hi = "39393939-3939-3939-3939-393939393939";
	struct ibv_device d;
	struct rcm_facts f;
	char pos[512], key[128];

	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 2;
	}
	snprintf(key, sizeof(key), "%s|%s", lo, hi);

	snprintf(dir, sizeof(dir), "%s/other", base);
	device(&d, dir, NULL);
	CHECK(!rcm_sys_ours(&d), "a device with no position file (another vendor's) is taken for the project's");

	snprintf(dir, sizeof(dir), "%s/end1", base);
	snprintf(pos, sizeof(pos), "soft1000 present 1 keep_paths 1 send_first 1 local %s peer %s drop_pending 1 "
		 "lost_dropped 0 revive 1 controller ok", lo, hi);
	device(&d, dir, pos);
	CHECK(rcm_sys_ours(&d), "a device of the module is not taken for the project's");
	CHECK(!rcm_sys_facts(&d, NULL, &f) && !strcmp(f.key, key) && f.end == 1, "end 1: key %s, end %u", f.key, f.end);

	snprintf(dir, sizeof(dir), "%s/end2", base);
	snprintf(pos, sizeof(pos), "0000:c7:00.5/2 present 1 keep_paths 1 send_first 0 local %s peer %s drop_pending 0",
		 hi, lo);
	device(&d, dir, pos);
	CHECK(!rcm_sys_facts(&d, NULL, &f) && !strcmp(f.key, key) && f.end == 2, "end 2: key %s, end %u", f.key, f.end);

	snprintf(dir, sizeof(dir), "%s/upper", base);
	device(&d, dir, "x present 1 local 38383838-3838-3838-3838-383838383838 peer "
	       "39393939-3939-3939-3939-39393939393A");
	CHECK(!rcm_sys_facts(&d, NULL, &f) && strstr(f.key, "39393939393a"), "the key is not in lower case: %s", f.key);

	snprintf(dir, sizeof(dir), "%s/short", base);
	device(&d, dir, "x present 1 local 3838 peer 3939");
	CHECK(!rcm_sys_ours(&d), "a position file with no whole UUIDs is taken for the project's");

	/* not served, each with its line: a domain UUID of all zeros (the module's for a peer that gave no identity; the
	 * key would rest on one end's UUID), at either end; the same UUID at both ends (both would be the same end). A
	 * well-formed position says nothing. RDMANY_TEST_CM_KEY_ANY_UUID=1, in a testing build of the seam, takes the
	 * check away: this program then fails at the first of these rows (build-rdmacm.sh, its run that must fail). */
	{
		static const struct {
			const char *name, *local, *peer, *line;
		} refused[] = {
			{ "zero-peer", "38383838-3838-3838-3838-383838383838", "00000000-0000-0000-0000-000000000000",
			  "an all-zero domain UUID (a peer that gave no identity)" },
			{ "zero-local", "00000000-0000-0000-0000-000000000000", "39393939-3939-3939-3939-393939393939",
			  "an all-zero domain UUID (a peer that gave no identity)" },
			{ "same-uuid", "38383838-3838-3838-3838-383838383838", "38383838-3838-3838-3838-383838383838",
			  "the same domain UUID at both ends" },
		};
		char said[2048];

		for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
			int ours;

			snprintf(dir, sizeof(dir), "%s/%s", base, refused[i].name);
			snprintf(pos, sizeof(pos), "0000:c7:00.5/1 present 1 keep_paths 1 local %s peer %s", refused[i].local,
				 refused[i].peer);
			device(&d, dir, pos);
			ours = said_by(&d, said, sizeof(said));
			CHECK(!ours, "%s: a position with %s is taken for the project's", refused[i].name, refused[i].line);
			CHECK(rcm_sys_facts(&d, NULL, &f), "%s: a position with %s gives facts (key %s)", refused[i].name,
			      refused[i].line, f.key);
			CHECK(strstr(said, "rdmany cm: ") && strstr(said, ": not served: its `position` names ") &&
			      strstr(said, refused[i].line), "%s: no line that says why (\"%s\"): '%s'", refused[i].name,
			      refused[i].line, said);
		}
		snprintf(dir, sizeof(dir), "%s/well-formed", base);
		snprintf(pos, sizeof(pos), "0000:c7:00.5/1 present 1 keep_paths 1 local %s peer %s", lo, hi);
		device(&d, dir, pos);
		CHECK(said_by(&d, said, sizeof(said)), "a well-formed position is not taken for the project's");
		CHECK(!said[0], "a well-formed position is said about: '%s'", said);
	}

	snprintf(pos, sizeof(pos), "rm -rf %s", base);
	if (system(pos))
		g_failed++;
	printf("cm_sys: %d checks, %d failed\n", g_checks, g_failed);
	return g_failed != 0;
}
