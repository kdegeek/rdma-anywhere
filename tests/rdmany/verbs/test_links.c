// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * test_links - the provider glue's table of the engine's links (rdmany/verbs/rdmany_links.h), without
 * rdma-core: which entry a link's name reported by the engine designates, and readers that look while a writer
 * makes and empties entries (built under the thread sanitizer too: make check).
 *
 *   test_links      exit 0 when every check passes
 */
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "rdmany_links.h"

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

static void names(void)
{
	/* the name itself, or a lane of it */
	CHECK(rdmany_link_names("c0n1", "c0n1"), "exact");
	CHECK(rdmany_link_names("rc:55d0c4a0", "rc:55d0c4a0@10"), "a lane of the cable");
	CHECK(rdmany_link_names("rc:55d0c4a0", "rc:55d0c4a0@"), "an empty tag is still a lane");
	/* never a name that merely begins the reported one, nor the other way round */
	CHECK(!rdmany_link_names("c0n1", "c0n12"), "c0n12 is not c0n1");
	CHECK(!rdmany_link_names("c0n12", "c0n1"), "c0n1 is not c0n12");
	CHECK(!rdmany_link_names("rc:55d0c4a", "rc:55d0c4a0"), "a longer pointer");
	CHECK(!rdmany_link_names("rc:55d0c4a0", "rc:55d0c4a"), "a shorter pointer");
	CHECK(!rdmany_link_names("c1n1", "c0n1"), "another cable");
	CHECK(!rdmany_link_names("", "c0n1"), "a free entry names nothing");
	CHECK(!rdmany_link_names("", ""), "a free entry names nothing, not even an empty name");
}

static void table(void)
{
	struct rdmany_link tab[4];
	char label[RDMANY_LINK_LABEL_MAX];
	int qps = -1;

	memset(tab, 0, sizeof(tab));
	struct rdmany_link *a = rdmany_links_get(tab, 4, "c0n1", "rdmany0 (toward node 1)");
	struct rdmany_link *b = rdmany_links_get(tab, 4, "c0n12", "rdmany0 (toward node 12)");
	CHECK(a && b && a != b, "two entries");
	CHECK(rdmany_links_get(tab, 4, "c0n1", "again") == a, "the same name, the same entry");
	__atomic_store_n(&a->qps, 2, __ATOMIC_RELAXED);
	/* the loss of the review's example: on c0n12, which has no queue pair, while c0n1 has two */
	CHECK(rdmany_links_find(tab, 4, "c0n12", &qps, label, sizeof(label)) && qps == 0 &&
	      !strcmp(label, "rdmany0 (toward node 12)"), "a loss on c0n12 credited to c0n12 (qps %d, label %s)", qps, label);
	CHECK(rdmany_links_find(tab, 4, "c0n1", &qps, label, sizeof(label)) && qps == 2 &&
	      !strcmp(label, "rdmany0 (toward node 1)"), "a loss on c0n1 (qps %d, label %s)", qps, label);
	CHECK(rdmany_links_find(tab, 4, "c0n1@3", &qps, label, sizeof(label)) && qps == 2, "a loss on a lane of c0n1");
	CHECK(!rdmany_links_find(tab, 4, "c0n123", &qps, label, sizeof(label)), "a link this process never opened");
	/* emptied: nothing designates it any more, and its place is taken by the next one, with no queue pair */
	rdmany_links_put(a);
	CHECK(!rdmany_links_find(tab, 4, "c0n1", &qps, label, sizeof(label)), "an emptied entry");
	struct rdmany_link *c = rdmany_links_get(tab, 4, "rc:55d0c4a0", "rdmany1");
	CHECK(c == a && __atomic_load_n(&c->qps, __ATOMIC_RELAXED) == 0, "the free entry reused, its count reset");
	CHECK(rdmany_links_get(tab, 4, "x1", "x") && rdmany_links_get(tab, 4, "x2", "x") && !rdmany_links_get(tab, 4, "x3", "x"),
	      "a full table makes no fifth entry");
	/* a name as long as the entry holds, and one longer (cut: it then names nothing reported in full) */
	char longname[RDMANY_LINK_SPEC_MAX + 8];
	memset(tab, 0, sizeof(tab));
	memset(longname, 'n', sizeof(longname) - 1);
	longname[sizeof(longname) - 1] = '\0';
	longname[RDMANY_LINK_SPEC_MAX - 1] = '\0';
	CHECK(rdmany_links_get(tab, 4, longname, "l") && rdmany_links_find(tab, 4, longname, &qps, label, sizeof(label)),
	      "the longest name the entry holds");
}

/* One writer (the glue under g_lock) makes and empties entries over and over, each time with names of other
 * lengths over the bytes of the one before, and two readers (the engine's threads, in the hook) look meanwhile.
 * A reader must never see a name with another name's label: every label is "label of " and its own name. */
static struct rdmany_link g_tab[3];
static int g_stop, g_torn, g_found;
static const char *const g_names[] = { "c0n1", "c0n12345", "c0n12", "rc:55d0c4a0", "c1n7", "rc:55d0c4a0123456" };
#define NNAMES (int)(sizeof(g_names) / sizeof(g_names[0]))

static void *writer(void *arg)
{
	char label[RDMANY_LINK_LABEL_MAX];
	(void)arg;
	for (unsigned k = 0; !__atomic_load_n(&g_stop, __ATOMIC_RELAXED); k++) {
		const char *name = g_names[k % NNAMES];
		snprintf(label, sizeof(label), "label of %s", name);
		struct rdmany_link *l = rdmany_links_get(g_tab, 3, name, label);
		if (l) {
			__atomic_store_n(&l->qps, (int)strlen(name), __ATOMIC_RELAXED);
			if (k & 1)
				rdmany_links_put(l);
		}
		if (k % 3 == 0)
			for (int i = 0; i < 3; i++)
				rdmany_links_put(&g_tab[i]);
	}
	return NULL;
}

static void *reader(void *arg)
{
	char label[RDMANY_LINK_LABEL_MAX], want[RDMANY_LINK_LABEL_MAX];
	unsigned k = (unsigned)(size_t)arg;
	int qps;
	while (!__atomic_load_n(&g_stop, __ATOMIC_RELAXED)) {
		const char *name = g_names[k++ % NNAMES];
		if (!rdmany_links_find(g_tab, 3, name, &qps, label, sizeof(label)))
			continue;
		__atomic_add_fetch(&g_found, 1, __ATOMIC_RELAXED);
		snprintf(want, sizeof(want), "label of %s", name);
		if (strcmp(label, want) || (qps && qps != (int)strlen(name)))
			__atomic_add_fetch(&g_torn, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

static void race(void)
{
	pthread_t w, r[2];
	struct timespec run = { 0, 300000000 };

	memset(g_tab, 0, sizeof(g_tab));
	pthread_create(&w, NULL, writer, NULL);
	pthread_create(&r[0], NULL, reader, (void *)0);
	pthread_create(&r[1], NULL, reader, (void *)3);
	nanosleep(&run, NULL);
	__atomic_store_n(&g_stop, 1, __ATOMIC_RELAXED);
	pthread_join(w, NULL);
	pthread_join(r[0], NULL);
	pthread_join(r[1], NULL);
	CHECK(g_found > 0, "the readers found nothing in 300 ms");
	CHECK(g_torn == 0, "%d of %d lookups saw a name with another entry's label or count", g_torn, g_found);
}

int main(void)
{
	names();
	table();
	race();
	printf("test_links: %d checks, %d failed\n", g_checks, g_failed);
	return g_failed != 0;
}
