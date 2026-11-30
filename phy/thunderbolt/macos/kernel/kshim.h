/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * kshim.h - what the Linux link core (linkcore.c, linkcore.h, compiled in place) takes
 * from a kernel, over the Mac kernel's public interfaces, for this kernel
 * extension. It gives exactly what the user-level model's shim gives
 * (tests/rdmany/linkcore/kshim.h): a sleeping lock, the core's non-sleeping
 * lock (served here by the sleeping one: see below), lists, zeroed allocation
 * freed without its size, the
 * write barrier, READ_ONCE/WRITE_ONCE, min, container_of, two log macros, the
 * fixed-width types, the error numbers, and the C library's string and
 * snprintf functions.
 *
 * linkcore.h includes "kshim.h" when __KERNEL__ is not defined. A Mac kernel build
 * defines KERNEL and never __KERNEL__; it puts this directory, and compat/
 * (the stand-in for <linux/types.h>), on the include path. The user-level
 * model's kshim.h is never on that path.
 *
 * From C++ (the shell): include this file first, outside any extern "C",
 * then linkcore.h inside extern "C" { } (linkcore.h declares the core's functions with
 * no linkage of its own).
 *
 * Before any lock of the core is taken, rtbm_kshim_init() must have run (the
 * module's start routine); rtbm_kshim_fini() runs at the module's stop, when
 * no position is left.
 */
#ifndef RTBM_KSHIM_H
#define RTBM_KSHIM_H

#if !defined(KERNEL)
#error "this kshim.h is the Mac kernel's (build with -DKERNEL); user-level tests use tests/rdmany/linkcore/kshim.h"
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/errno.h>
#include <libkern/libkern.h>    /* snprintf; it includes <string.h>: memcpy, memcmp, memset */
#include <IOKit/IOLib.h>        /* IOMallocZero, IOFree, IOLog; IOLocks.h */

/* IOLib.h defines a deprecated min() that warns at each use: the core's is the plain one */
#undef min
#define min(a, b)               ((a) < (b) ? (a) : (b))

#if !defined(ESHUTDOWN) || !defined(EOPNOTSUPP) || !defined(ENOTCONN) || !defined(ENETDOWN)
#error "sys/errno.h did not give the network error numbers the core uses"
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
/* as in the Linux kernel and the model's shim: what %llu prints (the core's log lines print u64 so). On a
 * Mac uint64_t is this same type; spelt out so that `make shimcheck` on Linux checks the formats too. */
typedef unsigned long long u64;

/* ---- ordering ---------------------------------------------------------------------------- */

#define READ_ONCE(x)            (*(volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v)        (*(volatile __typeof__(x) *)&(x) = (v))
/* Stores before it reach memory, the device's view included, before stores after it: the same
 * instruction as Linux's wmb() on arm64 (descriptors in memory, then the index word in device memory). */
#if defined(__arm64__) || defined(__aarch64__)
#define wmb()                   __asm__ __volatile__("dsb st" ::: "memory")
#define rtbm_cpu_relax()        __asm__ __volatile__("yield" ::: "memory")
#elif defined(__x86_64__)
#define wmb()                   __asm__ __volatile__("sfence" ::: "memory")
#define rtbm_cpu_relax()        __asm__ __volatile__("pause" ::: "memory")
#else
#error "no write barrier for this architecture"
#endif

#define container_of(p, t, m)   ((t *)(void *)((char *)(p) - offsetof(t, m)))

/* ---- logging: IOLog, never under the core's bell (spinlock_t; the core never logs there) -- */

#define pr_info(...)            IOLog(__VA_ARGS__)
#define pr_warn(...)            IOLog(__VA_ARGS__)

/* ---- allocation ---------------------------------------------------------------------------- */

/* kzalloc/kfree: IOMallocZero and IOFree, the size kept in a 16-byte header, since kfree() is given no
 * size and IOFree() needs it. May block: never under the core's bell (spinlock_t; the core never does). */
#define GFP_KERNEL              0
#define RTBM_KSHIM_HDR          16u
#define RTBM_KSHIM_MAGIC        0x52544b4du     /* "RTKM" */

static inline void *rtbm_kzalloc(size_t n)
{
	uint8_t *p;

	if (n > SIZE_MAX - RTBM_KSHIM_HDR)
		return NULL;
	p = (uint8_t *)IOMallocZero((vm_size_t)(n + RTBM_KSHIM_HDR));
	if (!p)
		return NULL;
	/* IOMalloc promises no alignment; the core's structures hold 64-bit words */
	if ((uintptr_t)p & (RTBM_KSHIM_HDR - 1)) {
		IOFree(p, (vm_size_t)(n + RTBM_KSHIM_HDR));
		return NULL;
	}
	*(uint64_t *)(void *)p = (uint64_t)(n + RTBM_KSHIM_HDR);
	*(uint32_t *)(void *)(p + 8) = RTBM_KSHIM_MAGIC;
	return p + RTBM_KSHIM_HDR;
}

static inline void rtbm_kfree(const void *q)
{
	uint8_t *p;

	if (!q)
		return;
	p = (uint8_t *)q - RTBM_KSHIM_HDR;
	if (*(uint32_t *)(void *)(p + 8) != RTBM_KSHIM_MAGIC) {
		IOLog("rdmany_tb: kfree of memory that kzalloc did not give: left as it is\n");
		return;
	}
	*(uint32_t *)(void *)(p + 8) = 0;
	IOFree(p, (vm_size_t)*(uint64_t *)(void *)p);
}

#define kzalloc(n, f)           rtbm_kzalloc(n)
#define kfree(p)                rtbm_kfree(p)

/* ---- the sleeping lock (Linux: struct mutex) ----------------------------------------------- */

/* A sleeping lock with no allocation of its own: the Mac's mutexes are opaque and must be allocated, and
 * the core frees a lane (kfree) without destroying the locks inside it. Each struct mutex is a word that
 * says it is held; one IOLock of the module protects every such word, and a waiter sleeps on the
 * structure's address under it (IOLockSleep, IOLockWakeup). As Linux's mutex: it may sleep, it is not
 * recursive, it is released by its holder, it is never taken in interrupt context. Unlike Linux's it
 * does not spin before sleeping and lends no priority to its holder. */
struct mutex {
	volatile uint32_t held;
	uint32_t waiters;
};

int  rtbm_kshim_init(void);
void rtbm_kshim_fini(void);
void rtbm_mutex_lock(struct mutex *m);
void rtbm_mutex_unlock(struct mutex *m);

static inline void mutex_init(struct mutex *m)
{
	m->held = 0;
	m->waiters = 0;
}
#define mutex_lock(m)           rtbm_mutex_lock(m)
#define mutex_unlock(m)         rtbm_mutex_unlock(m)

/* ---- the non-sleeping lock (Linux: spinlock_t with spin_lock_irqsave) ---------------------- */

/* On Linux this lock masks interrupts because an interrupt handler may take it. In this extension nothing
 * runs in interrupt context: the rings the core drives raise no interrupt, the janitor is a timer on a work
 * loop's thread, and every other caller is a process's call or the system's termination or sleep thread.
 * So the core's non-sleeping lock is served by the same lock as its sleeping one (a held word under the
 * module's one IOLock): distinct locks nest as on Linux (the back end takes its own inside the core's), a
 * holder may be preempted without making a waiter spin, and the extension needs no kernel interface for
 * masking interrupts (the public headers offer none that a third-party extension can rely on). The rule
 * for what runs under it stays Linux's: short, and nothing that waits for a process or for the hardware.
 * `flags` is kept for the core's sake and carries nothing. */
typedef struct mutex spinlock_t;

#define spin_lock_init(l)       mutex_init(l)
#define spin_lock_irqsave(l, flags) \
	do { (flags) = 0; rtbm_mutex_lock(l); } while (0)
#define spin_unlock_irqrestore(l, flags) \
	do { (void)(flags); rtbm_mutex_unlock(l); } while (0)

/* ---- lists (Linux's list_head, the operations the core uses) -------------------------------- */

struct list_head {
	struct list_head *next, *prev;
};

static inline void INIT_LIST_HEAD(struct list_head *h)
{
	h->next = h;
	h->prev = h;
}

static inline int list_empty(const struct list_head *h)
{
	return h->next == h;
}

static inline void list_add_tail(struct list_head *n, struct list_head *h)
{
	struct list_head *last = h->prev;

	n->next = h;
	n->prev = last;
	last->next = n;
	h->prev = n;
}

static inline void list_del(struct list_head *n)
{
	n->prev->next = n->next;
	n->next->prev = n->prev;
	n->next = n;
	n->prev = n;
}

#define list_entry(p, t, m)     container_of(p, t, m)
#define list_for_each_entry(it, head, m) \
	for (it = list_entry((head)->next, __typeof__(*it), m); &it->m != (head); \
	     it = list_entry(it->m.next, __typeof__(*it), m))
#define list_for_each_entry_safe(it, nx, head, m) \
	for (it = list_entry((head)->next, __typeof__(*it), m), \
	     nx = list_entry(it->m.next, __typeof__(*it), m); \
	     &it->m != (head); \
	     it = nx, nx = list_entry(nx->m.next, __typeof__(*nx), m))

#ifdef __cplusplus
}
#endif

#endif /* RTBM_KSHIM_H */
