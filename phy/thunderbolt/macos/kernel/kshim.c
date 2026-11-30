/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * kshim.c - the one piece of kshim.h that is not inline: the sleeping lock,
 * over a single IOLock of the module (see kshim.h). Mac kernel only.
 */
#include "kshim.h"

static IOLock *rtbm_kshim_lock;

int rtbm_kshim_init(void)
{
	if (!rtbm_kshim_lock)
		rtbm_kshim_lock = IOLockAlloc();
	return rtbm_kshim_lock ? 0 : -ENOMEM;
}

void rtbm_kshim_fini(void)
{
	if (rtbm_kshim_lock)
		IOLockFree(rtbm_kshim_lock);
	rtbm_kshim_lock = NULL;
}

void rtbm_mutex_lock(struct mutex *m)
{
	IOLockLock(rtbm_kshim_lock);
	while (m->held) {
		m->waiters++;
		/* uninterruptible as Linux's mutex_lock; every holder of a core lock releases it in bounded
		 * time (no core lock is held across a wait for a process) */
		IOLockSleep(rtbm_kshim_lock, (void *)m, THREAD_UNINT);
		m->waiters--;
	}
	m->held = 1;
	IOLockUnlock(rtbm_kshim_lock);
}

void rtbm_mutex_unlock(struct mutex *m)
{
	IOLockLock(rtbm_kshim_lock);
	m->held = 0;
	if (m->waiters)
		IOLockWakeup(rtbm_kshim_lock, (void *)m, false);
	IOLockUnlock(rtbm_kshim_lock);
}
