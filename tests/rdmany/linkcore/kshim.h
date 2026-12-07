/* SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB) */
/* kshim.h - the few kernel services linkcore.c and hw_soft.c use, in user space, for tests/rdmany/linkcore. */
#ifndef LCORE_KSHIM_H
#define LCORE_KSHIM_H

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef unsigned long long u64;		/* as in the kernel: what %llu prints */

#define GFP_KERNEL 0
#define kzalloc(n, f)	calloc(1, n)
#define kfree(p)	free(p)
#define READ_ONCE(x)	(*(volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v) (*(volatile __typeof__(x) *)&(x) = (v))
#define wmb()		__sync_synchronize()
#define min(a, b)	((a) < (b) ? (a) : (b))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))

/* kshim_warns, kshim_infos: lines so far, for a test that counts them; kshim_lines: the last
 * KSHIM_LINES lines, kshim_nlines written in all, kshim_last the latest */
#define KSHIM_LINES	8
extern int kshim_quiet, kshim_warns, kshim_infos;
extern char kshim_lines[KSHIM_LINES][1024];
extern unsigned int kshim_nlines;
/* kshim_watch: a test's text; every line written that holds it counts in kshim_watched */
extern const char *kshim_watch;
extern unsigned int kshim_watched;
#define kshim_last	(kshim_lines[(kshim_nlines + KSHIM_LINES - 1) % KSHIM_LINES])
#define kshim_keep(...)	do { char *l_ = kshim_lines[kshim_nlines++ % KSHIM_LINES]; \
			     snprintf(l_, sizeof(kshim_lines[0]), __VA_ARGS__); \
			     if (kshim_watch && strstr(l_, kshim_watch)) kshim_watched++; } while (0)
#define pr_info(...)	do { kshim_infos++; kshim_keep(__VA_ARGS__); \
			     if (!kshim_quiet) fprintf(stderr, "  [k] " __VA_ARGS__); } while (0)
#define pr_warn(...)	do { kshim_warns++; kshim_keep(__VA_ARGS__); \
			     if (!kshim_quiet) fprintf(stderr, "  [k!] " __VA_ARGS__); } while (0)

/* locks that refuse to be taken twice by their holder: a wrong lock order in the core ends the test */
struct mutex { pthread_mutex_t m; };
typedef struct mutex spinlock_t;
static inline void mutex_init(struct mutex *m)
{
	pthread_mutexattr_t a;

	pthread_mutexattr_init(&a);
	pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ERRORCHECK);
	pthread_mutex_init(&m->m, &a);
}
static inline void mutex_lock(struct mutex *m)
{
	if (pthread_mutex_lock(&m->m)) { fprintf(stderr, "kshim: a lock taken twice\n"); abort(); }
}
static inline void mutex_unlock(struct mutex *m)
{
	if (pthread_mutex_unlock(&m->m)) { fprintf(stderr, "kshim: a lock released by a stranger\n"); abort(); }
}
#define spin_lock_init(l)		mutex_init(l)
#define spin_lock_irqsave(l, f)		do { (void)(f); mutex_lock(l); } while (0)
#define spin_unlock_irqrestore(l, f)	do { (void)(f); mutex_unlock(l); } while (0)

struct list_head { struct list_head *next, *prev; };
static inline void INIT_LIST_HEAD(struct list_head *h) { h->next = h->prev = h; }
static inline int list_empty(const struct list_head *h) { return h->next == h; }
static inline void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->prev = h->prev; n->next = h; h->prev->next = n; h->prev = n;
}
static inline void list_del(struct list_head *n)
{
	n->prev->next = n->next; n->next->prev = n->prev; n->next = n->prev = n;
}
#define list_entry(p, t, m) container_of(p, t, m)
#define list_for_each_entry(pos, head, m) \
	for (pos = list_entry((head)->next, __typeof__(*pos), m); &pos->m != (head); \
	     pos = list_entry(pos->m.next, __typeof__(*pos), m))
#define list_for_each_entry_safe(pos, n, head, m) \
	for (pos = list_entry((head)->next, __typeof__(*pos), m), \
	     n = list_entry(pos->m.next, __typeof__(*pos), m); &pos->m != (head); \
	     pos = n, n = list_entry(n->m.next, __typeof__(*n), m))
#define list_first_entry_or_null(head, t, m) (list_empty(head) ? NULL : list_entry((head)->next, t, m))

/* what hands.c uses besides: a counter, the kernel's warning once per site (a line counted in kshim_warns, as the
 * kernel's log would show it), and struct ib_mr's place in struct rdmanyk_mr (hands.h): nothing of it is read */
typedef struct { int counter; } atomic_t;
static inline void atomic_set(atomic_t *a, int v) { a->counter = v; }
static inline int atomic_read(const atomic_t *a) { return a->counter; }
static inline void atomic_inc(atomic_t *a) { a->counter++; }
static inline void atomic_dec(atomic_t *a) { a->counter--; }
#define WARN_ON_ONCE(c) ({ static bool said_; bool w_ = !!(c); \
			   if (w_ && !said_) { said_ = true; pr_warn("WARNING: %s:%d: WARN_ON_ONCE(%s)\n", __FILE__, __LINE__, #c); } \
			   w_; })
struct ib_mr { u32 lkey, rkey; };

#endif
