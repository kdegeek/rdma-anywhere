// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * perftest on macOS: the Linux interfaces perftest calls that macOS lacks, and
 * perftest's clock calibration (in place of get_clock.c, which reads
 * /proc/cpuinfo and calibrates against gettimeofday()).
 *
 * The clock. On arm64 perftest counts time with the generic timer's virtual
 * count, CNTVCT_EL0 (get_cycles() in get_clock.h, unchanged). Its frequency is
 * CNTFRQ_EL0: 24 MHz on the M1 (one tick every 41.67 ns, the Mach timebase's
 * unit too), and 1,000 MHz on an M5 Max, where mach_absolute_time() still
 * counts in 24 MHz units: there the two are different counts (measured on
 * macOS 26.4: CNTVCT_EL0 advances 1,000.000 MHz against the clock). So
 * get_cpu_mhz() returns CNTFRQ_EL0's frequency when the Mach timebase agrees
 * with it, and otherwise measures the counter against the clock for 50 ms
 * and takes whichever of the two the counter really keeps (or, if neither,
 * the rate measured), saying so. Dividing by the timebase's 24 MHz on such a
 * Mac made every latency 41.67 times too long and every rate as much too low.
 *
 * CPU affinity. macOS binds no thread to a processor (its affinity tags are a
 * hint, and Apple silicon ignores them): sched_setaffinity(),
 * sched_getaffinity() and pthread_setaffinity_np() fail with ENOTSUP, and
 * sched_getcpu() with ENOSYS. perftest's NUMA code finds no libnuma and stays
 * out of the way.
 *
 * sysconf(): every call of perftest's comes here (perftest-darwin.h); the
 * glibc name _SC_LEVEL1_DCACHE_LINESIZE is answered from hw.cachelinesize,
 * the others are the system's.
 *
 * pthread_condattr_setclock(): ENOTSUP (macOS's condition variables wait on
 * the realtime clock only); only --run_infinitely asks for it.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sched.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include <get_clock.h>	/* perftest's own header, through -I<perftest>/src */

static double timebase_mhz(void)
{
	mach_timebase_info_data_t tb;

	if (mach_timebase_info(&tb) || !tb.numer || !tb.denom)
		return 0;
	/* mach_absolute_time() * numer / denom = nanoseconds: ticks per microsecond = 1000 * denom / numer */
	return 1000.0 * tb.denom / tb.numer;
}

static double cntfrq_mhz(void)
{
#if defined(__aarch64__)
	uint64_t f;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return f / 1e6;
#else
	return 0;
#endif
}

/* What the counter get_cycles() reads really advances by, in MHz, against the clock over 50 ms; 0 off arm64. */
static double counted_mhz(void)
{
#if defined(__aarch64__)
	struct timespec nap = { 0, 50000000 };
	uint64_t n0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), n1;
	cycles_t c0 = get_cycles(), c1;

	nanosleep(&nap, NULL);
	c1 = get_cycles();
	n1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	return n1 > n0 ? (double)(c1 - c0) * 1000.0 / (double)(n1 - n0) : 0;
#else
	return 0;
#endif
}

static int near(double a, double b)
{
	return b > 0 && (a > b ? a - b : b - a) / b <= 0.01;
}

double get_cpu_mhz(int no_cpu_freq_warn)
{
	static double cached;
	double f, t;

	(void)no_cpu_freq_warn;
	if (cached != 0.0)
		return cached;
	f = cntfrq_mhz();
	t = timebase_mhz();
	if (f > 0 && t > 0 && !near(f, t)) {
		/* two different counts (an M5 Max: 1,000 MHz and 24 MHz): which does get_cycles() keep? */
		double m = counted_mhz();
		double take = near(m, f) ? f : near(m, t) ? t : m > 0 ? m : f;

		fprintf(stderr, "perftest (macOS): CNTFRQ_EL0 says %.6f MHz, the Mach timebase %.6f MHz, the counter advances "
			"%.3f MHz against the clock: using %.6f MHz\n", f, t, m, take);
		f = take;
	}
	if (f <= 0)
		f = t;
	cached = f;
	return cached;
}

#undef sysconf
long perftest_darwin_sysconf(int name)
{
	int64_t v = 0;
	size_t len = sizeof(v);

	if (name != _SC_LEVEL1_DCACHE_LINESIZE)
		return sysconf(name);
	if (sysctlbyname("hw.cachelinesize", &v, &len, NULL, 0) || v <= 0)
		return 0;	/* perftest then falls back to its default */
	return (long)v;
}

int perftest_darwin_cpu_count(const cpu_set_t *set)
{
	size_t i;
	int n = 0;

	for (i = 0; i < sizeof(set->__bits) / sizeof(set->__bits[0]); i++)
		n += __builtin_popcountl(set->__bits[i]);
	return n;
}

int sched_setaffinity(pid_t pid, size_t size, const cpu_set_t *set)
{
	(void)pid;
	(void)size;
	(void)set;
	fprintf(stderr, "perftest (macOS): a thread cannot be bound to a processor on macOS\n");
	errno = ENOTSUP;
	return -1;
}

int sched_getaffinity(pid_t pid, size_t size, cpu_set_t *set)
{
	(void)pid;
	(void)size;
	(void)set;
	errno = ENOTSUP;
	return -1;
}

int pthread_setaffinity_np(pthread_t thread, size_t size, const cpu_set_t *set)
{
	(void)thread;
	(void)size;
	(void)set;
	return ENOTSUP;
}

int pthread_condattr_setclock(pthread_condattr_t *attr, clockid_t clock_id)
{
	(void)attr;
	(void)clock_id;
	return ENOTSUP;
}

int sched_getcpu(void)
{
	errno = ENOSYS;
	return -1;
}
