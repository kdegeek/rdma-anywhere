/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * Unnamed POSIX semaphores for librdmacm and its examples on macOS (rdma-core/macos/build-rdmacm.sh puts this
 * directory first on the include path, so that this file stands for the system's <semaphore.h>). macOS declares
 * sem_init() and answers it with ENOSYS: librdmacm's fastlock (cma.h) would then exclude nobody under contention,
 * and rping would not wait for its events. Here a semaphore is a count under a mutex and a condition, in the
 * process (pshared 0 only; another value: ENOSYS, as the system says). The named ones (sem_open) are not used.
 */
#ifndef RDMANY_DARWIN_SEMAPHORE_H
#define RDMANY_DARWIN_SEMAPHORE_H

#include <errno.h>
#include <pthread.h>

typedef struct {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	unsigned int value;
} rdmany_sem_t;

static inline int rdmany_sem_init(rdmany_sem_t *s, int pshared, unsigned int value)
{
	if (pshared) {
		errno = ENOSYS;
		return -1;
	}
	pthread_mutex_init(&s->lock, NULL);
	pthread_cond_init(&s->cond, NULL);
	s->value = value;
	return 0;
}

static inline int rdmany_sem_destroy(rdmany_sem_t *s)
{
	pthread_cond_destroy(&s->cond);
	pthread_mutex_destroy(&s->lock);
	return 0;
}

static inline int rdmany_sem_wait(rdmany_sem_t *s)
{
	pthread_mutex_lock(&s->lock);
	while (!s->value)
		pthread_cond_wait(&s->cond, &s->lock);
	s->value--;
	pthread_mutex_unlock(&s->lock);
	return 0;
}

static inline int rdmany_sem_trywait(rdmany_sem_t *s)
{
	int ret = 0;

	pthread_mutex_lock(&s->lock);
	if (s->value)
		s->value--;
	else
		ret = -1;
	pthread_mutex_unlock(&s->lock);
	if (ret)
		errno = EAGAIN;
	return ret;
}

static inline int rdmany_sem_post(rdmany_sem_t *s)
{
	pthread_mutex_lock(&s->lock);
	s->value++;
	pthread_cond_signal(&s->cond);
	pthread_mutex_unlock(&s->lock);
	return 0;
}

#define sem_t rdmany_sem_t
#define sem_init rdmany_sem_init
#define sem_destroy rdmany_sem_destroy
#define sem_wait rdmany_sem_wait
#define sem_trywait rdmany_sem_trywait
#define sem_post rdmany_sem_post

#endif
