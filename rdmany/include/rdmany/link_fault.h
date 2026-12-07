/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * link_fault.h - faults that a link's simulation puts on the frames reaching this end, for the tests of stage R2
 * (backend_link.c): a frame damaged (it arrives, and the link reports an error on it: rx_next gives -EBADMSG) or
 * dropped (it never arrives). Used by the emulation of the Linux link (tb_link_linux.c, RDMANY_TB_EMU_DAMAGE and
 * RDMANY_TB_EMU_DROP) and by the simulated link (link_sim.c, RDMANY_SIM_DAMAGE and RDMANY_SIM_DROP).
 *
 * A fault is a list of terms separated by commas; a frame that any term names gets it:
 *   K          the K-th frame that reaches this end (from 1)
 *   K+M        M frames in a row from the K-th
 *   /N         every N-th frame (N, 2N, 3N, ...)
 *   markD:M    the first M frames that carry the 16 bytes "#RDMANY-FAULT#D" anywhere (D a digit, 0 to 9): a test
 *              puts that marker in a message to have exactly its frames, and their resends, hit
 *   rand:P     each frame with probability P (a decimal number, 1e-4 or 0.0001), independently: a draw that hashes
 *              the frame's count with a seed, so that one seed gives the same frames again. The seed is
 *              RDMANY_FAULT_SEED (any number; unset: one from the clock and the process), mixed with the variable's
 *              name so that two lists of one process draw apart; each list with such a term prints its seed once
 *              ("rdmany: fault list <name>: random terms, seed <S>"), so that a run can be repeated. The suite's
 *              builds only (RDMANY_TESTING; rdma-core/linux/build-provider.sh names RDMANY_FAULT_SEED among the switches a build
 *              to be used must not carry): elsewhere the term ends the list, unread
 * Frames are counted over all the links of the driver in the process (the lanes of a striped link share one count),
 * hellos and acknowledgements included. Counts are atomic: the emulation's controller threads of several lanes may
 * count at once.
 */
#ifndef RDMANY_TBFAULT_H
#define RDMANY_TBFAULT_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef RDMANY_TESTING
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#endif

#define TBF_TERMS 8
#define TBF_MARK "#RDMANY-FAULT#"     /* and a digit: 16 bytes */

struct tbf {
	int on;
	int n;
	struct {
		char kind;              /* 'k' K, 'r' K+M, 'e' /N, 'm' markD:M, 'p' rand:P (a: P scaled to 2^64) */
		uint64_t a, b;
		unsigned digit;
	} t[TBF_TERMS];
	uint64_t count;                 /* frames seen (atomic) */
	uint64_t hits[10];              /* frames hit per marker (atomic) */
	uint64_t total;                 /* frames hit (atomic) */
	uint64_t seed;                  /* rand:P's draws (RDMANY_TESTING) */
};

/* A frame's draw for rand:P (splitmix64 of the seed and the frame's count). */
static inline uint64_t tbf_mix(uint64_t z)
{
	z += 0x9E3779B97F4A7C15ull;
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
	return z ^ (z >> 31);
}

/* Read the list in variable `name`; nothing set: no fault. */
static inline void tbf_parse(struct tbf *f, const char *name)
{
	const char *v = getenv(name);

	memset(f, 0, sizeof(*f));
	while (v && *v && f->n < TBF_TERMS) {
		char *end = NULL;
		if (*v == '/') {
			f->t[f->n].kind = 'e';
			f->t[f->n].a = strtoull(v + 1, &end, 0);
		} else if (!strncmp(v, "mark", 4) && v[4] >= '0' && v[4] <= '9' && v[5] == ':') {
			f->t[f->n].kind = 'm';
			f->t[f->n].digit = (unsigned)(v[4] - '0');
			f->t[f->n].b = strtoull(v + 6, &end, 0);
#ifdef RDMANY_TESTING
		} else if (!strncmp(v, "rand:", 5)) {
			double p = strtod(v + 5, &end);
			f->t[f->n].kind = 'p';
			f->t[f->n].a = !(p > 0) ? 0 : p >= 1.0 ? UINT64_MAX : (uint64_t)(p * 18446744073709551616.0);
#endif
		} else {
			f->t[f->n].a = strtoull(v, &end, 0);
			f->t[f->n].kind = 'k';
			if (end && *end == '+') {
				f->t[f->n].kind = 'r';
				f->t[f->n].b = strtoull(end + 1, &end, 0);
			}
		}
		if (!end || end == v)
			break;
		if (f->t[f->n].kind != 'e' || f->t[f->n].a)
			f->n++;
		v = *end == ',' ? end + 1 : end;
		if (*end && *end != ',')
			break;
	}
	f->on = f->n > 0;
#ifdef RDMANY_TESTING
	for (int i = 0; i < f->n; i++) {
		if (f->t[i].kind != 'p')
			continue;
		const char *sv = getenv("RDMANY_FAULT_SEED");
		struct timespec ts;
		uint64_t seed, h = 1469598103934665603ull;      /* FNV-1a of the variable's name */
		clock_gettime(CLOCK_REALTIME, &ts);
		seed = sv && *sv ? strtoull(sv, NULL, 0) :
		       tbf_mix((uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec) ^ (uint64_t)getpid();
		for (const char *c = name; *c; c++)
			h = (h ^ (uint8_t)*c) * 1099511628211ull;
		f->seed = tbf_mix(seed ^ h);
		fprintf(stderr, "rdmany: fault list %s: random terms, seed %llu (RDMANY_FAULT_SEED)\n", name,
			(unsigned long long)seed);
		break;
	}
#endif
}

static inline int tbf_marked(const uint8_t *d, uint32_t len, unsigned digit)
{
	char mark[17];

	memcpy(mark, TBF_MARK, 15);
	mark[15] = (char)('0' + digit);
	for (uint32_t i = 0; i + 16 <= len; i++)
		if (d[i] == '#' && !memcmp(d + i, mark, 16))
			return 1;
	return 0;
}

/* One frame (d, len) reaches this end: 1 if the fault hits it. */
static inline int tbf_hit(struct tbf *f, const uint8_t *d, uint32_t len)
{
	uint64_t n;
	int hit = 0;

	if (!f->on)
		return 0;
	n = __atomic_add_fetch(&f->count, 1, __ATOMIC_RELAXED);
	for (int i = 0; i < f->n && !hit; i++) {
		switch (f->t[i].kind) {
		case 'k':
			hit = n == f->t[i].a;
			break;
		case 'r':
			hit = n >= f->t[i].a && n < f->t[i].a + f->t[i].b;
			break;
		case 'e':
			hit = n % f->t[i].a == 0;
			break;
		case 'm':
			hit = d && tbf_marked(d, len, f->t[i].digit) &&
			      __atomic_add_fetch(&f->hits[f->t[i].digit], 1, __ATOMIC_RELAXED) <= f->t[i].b;
			break;
		case 'p':
			hit = f->t[i].a && tbf_mix(f->seed + n * 0x9E3779B97F4A7C15ull + (uint64_t)i) < f->t[i].a;
			break;
		}
	}
	if (hit)
		__atomic_add_fetch(&f->total, 1, __ATOMIC_RELAXED);
	return hit;
}

#endif /* RDMANY_TBFAULT_H */
