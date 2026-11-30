/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * tests/kstub/IOKit/IOLib.h - NOT the Mac's header: stand-in declarations of
 * the few Mac kernel calls kshim.h and kshim.c make, written here from their
 * names and argument types alone, so that `make shimcheck` can compile the
 * link core through the Mac kshim.h on a machine with no Mac SDK. Nothing is
 * linked or run against it.
 */
#ifndef RTBM_KSTUB_IOLIB_H
#define RTBM_KSTUB_IOLIB_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned long vm_size_t;
typedef int boolean_t;
#define FALSE 0
#define TRUE 1
#define THREAD_UNINT 0

typedef struct rtbm_kstub_iolock IOLock;

void *IOMallocZero(vm_size_t size);
void IOFree(void *address, vm_size_t size);
void IOLog(const char *format, ...) __attribute__((format(printf, 1, 2)));
IOLock *IOLockAlloc(void);
void IOLockFree(IOLock *lock);
void IOLockLock(IOLock *lock);
void IOLockUnlock(IOLock *lock);
int IOLockSleep(IOLock *lock, void *event, unsigned int interType);
void IOLockWakeup(IOLock *lock, void *event, bool oneThread);

#ifdef __cplusplus
}
#endif

/* the real header defines a min() that warns at each use: kshim.h must replace it */
#define min(a, b) (deprecated_min_used(a, b))

#endif
