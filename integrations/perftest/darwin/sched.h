/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * Stand-in for glibc's <sched.h> on macOS: the system's header, plus the CPU
 * set type and its macros, which perftest keeps in its parameters
 * (perftest_parameters.h: cpu_set_t cpu_affinity) and parses into
 * (parse_cpu_list). sched_setaffinity() and sched_getaffinity() fail with
 * ENOTSUP and sched_getcpu() with ENOSYS (darwin_compat.c): macOS binds no
 * thread to a processor and tells no thread where it runs.
 */
#ifndef PERFTEST_DARWIN_SCHED_H
#define PERFTEST_DARWIN_SCHED_H

#include_next <sched.h>

#include <stddef.h>
#include <string.h>
#include <sys/types.h>

#ifndef CPU_SETSIZE
#define CPU_SETSIZE 1024
#define PERFTEST_CPU_WORD_BITS (8 * sizeof(unsigned long))

typedef struct {
	unsigned long __bits[CPU_SETSIZE / (8 * sizeof(unsigned long))];
} cpu_set_t;

#define CPU_ZERO(s) memset((s), 0, sizeof(cpu_set_t))
#define CPU_SET(c, s)                                                          \
	((void)((size_t)(c) < CPU_SETSIZE &&                                   \
		((s)->__bits[(size_t)(c) / PERFTEST_CPU_WORD_BITS] |=          \
		 1ul << ((size_t)(c) % PERFTEST_CPU_WORD_BITS))))
#define CPU_CLR(c, s)                                                          \
	((void)((size_t)(c) < CPU_SETSIZE &&                                   \
		((s)->__bits[(size_t)(c) / PERFTEST_CPU_WORD_BITS] &=          \
		 ~(1ul << ((size_t)(c) % PERFTEST_CPU_WORD_BITS)))))
#define CPU_ISSET(c, s)                                                        \
	((size_t)(c) < CPU_SETSIZE &&                                          \
	 ((s)->__bits[(size_t)(c) / PERFTEST_CPU_WORD_BITS] >>                 \
	  ((size_t)(c) % PERFTEST_CPU_WORD_BITS)) & 1ul)
#define CPU_COUNT(s) perftest_darwin_cpu_count(s)

int perftest_darwin_cpu_count(const cpu_set_t *set);
int sched_setaffinity(pid_t pid, size_t size, const cpu_set_t *set);
int sched_getaffinity(pid_t pid, size_t size, cpu_set_t *set);
int sched_getcpu(void);
#endif /* CPU_SETSIZE */

#endif /* PERFTEST_DARWIN_SCHED_H */
