/* SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB) */
/*
 * osu-darwin-barrier.h - POSIX barriers for macOS, which has none, so that OSU's osu_latency_mt builds
 * there. Given to OSU's build on a Mac only, with CPPFLAGS="-include <this file>" (build-mpi-macos.sh); it defines
 * nothing elsewhere. A mutex, a condition variable and a generation count, so that a waiter woken spuriously
 * or late never leaves a barrier it has not passed.
 */
#ifndef RDMANY_OSU_DARWIN_BARRIER_H
#define RDMANY_OSU_DARWIN_BARRIER_H

#if defined(__APPLE__) && !defined(PTHREAD_BARRIER_SERIAL_THREAD)
#include <pthread.h>

#define PTHREAD_BARRIER_SERIAL_THREAD (-1)

typedef int pthread_barrierattr_t;

typedef struct {
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	unsigned int count;
	unsigned int arrived;
	unsigned int generation;
} pthread_barrier_t;

static inline int pthread_barrier_init(pthread_barrier_t *b, const pthread_barrierattr_t *attr,
				       unsigned int count)
{
	(void)attr;
	if (count == 0)
		return 22;	/* EINVAL */
	b->count = count;
	b->arrived = 0;
	b->generation = 0;
	pthread_mutex_init(&b->mutex, NULL);
	pthread_cond_init(&b->cond, NULL);
	return 0;
}

static inline int pthread_barrier_destroy(pthread_barrier_t *b)
{
	pthread_cond_destroy(&b->cond);
	pthread_mutex_destroy(&b->mutex);
	return 0;
}

static inline int pthread_barrier_wait(pthread_barrier_t *b)
{
	unsigned int gen;

	pthread_mutex_lock(&b->mutex);
	gen = b->generation;
	if (++b->arrived == b->count) {
		b->arrived = 0;
		b->generation++;
		pthread_cond_broadcast(&b->cond);
		pthread_mutex_unlock(&b->mutex);
		return PTHREAD_BARRIER_SERIAL_THREAD;
	}
	while (gen == b->generation)
		pthread_cond_wait(&b->cond, &b->mutex);
	pthread_mutex_unlock(&b->mutex);
	return 0;
}
#endif /* __APPLE__ */

#endif /* RDMANY_OSU_DARWIN_BARRIER_H */
