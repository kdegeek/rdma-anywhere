/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rdmany_links.h - the glue's table of the engine's links (provider.c).
 *
 * Each engine link this process has opened, by the name the engine knows it by, with the number of queue pairs
 * that live on it: what the provider needs when the engine says that a link is lost (rdmany_link_lost_hook), which
 * it may say from any thread and under its own locks. Entries are never freed, only emptied. They are written
 * under the glue's lock (g_lock) and read without it, which the hook must (the engine calls it under its own
 * locks, and the glue holds g_lock when it calls into the engine): each entry is a sequence lock. A writer makes
 * its sequence odd, stores the entry's bytes one by one as atomics with release order, then makes it even again
 * with release order; a reader loads the sequence and the bytes with acquire order and keeps its copy only if the
 * sequence was even and the same before and after (a reader that read a byte a writer stored sees that writer's
 * odd sequence, or a later one, at its second look). No standalone fence, which the thread sanitizer cannot follow.
 * So a reader never takes a
 * half-written name for a whole one (a name being written over an emptied entry's old bytes could read, for a
 * moment, as another link's name).
 *
 * In a header of its own so that a test reaches it without rdma-core (tests/rdmany/verbs).
 */
#ifndef RDMANY_LINKS_H
#define RDMANY_LINKS_H

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define RDMANY_LINK_SPEC_MAX	64	/* the engine's RDMANY_SPEC_MAX: a joined link's name holds several cables' */
#define RDMANY_LINK_LABEL_MAX	(64 + 16)	/* a device's name (IBV_SYSFS_NAME_MAX) and a few words */

struct rdmany_link {
	unsigned int seq;		/* odd while a writer is at the entry (atomic) */
	char spec[RDMANY_LINK_SPEC_MAX];	/* "" when free */
	char label[RDMANY_LINK_LABEL_MAX];
	int qps;			/* queue pairs with a twin on this link (atomic) */
	int rs_qps;			/* of those, whose owner reads their statuses (atomic; provider.c,
					 * rdmanydv_qp_reads_status): a loss of the link is an error for them, not a stop */
};

/*
 * Is `reported`, a link's name as the engine reports it to the hook, the link registered as `spec`? The engine
 * reports the name the link was opened with, or that name followed by "@<tag>" where a lower link speaks for it
 * (a lane of the cable: the stripe of one lane hands out the lane itself, link_stripe.c). Never a mere prefix:
 * routed links are named "c<cable>n<node>", and a loss on c0n12 is not c0n1's.
 */
static inline int rdmany_link_names(const char *spec, const char *reported)
{
	size_t n = strlen(spec);

	return n && !strncmp(reported, spec, n) && (reported[n] == '\0' || reported[n] == '@');
}

/* ---- writers (g_lock held: one at a time) ---- */

static inline void rdmany_link_write_begin(struct rdmany_link *l)
{
	__atomic_store_n(&l->seq, __atomic_load_n(&l->seq, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
}

static inline void rdmany_link_write_end(struct rdmany_link *l)
{
	__atomic_store_n(&l->seq, __atomic_load_n(&l->seq, __ATOMIC_RELAXED) + 1, __ATOMIC_RELEASE);
}

/* src into dst[cap], cut, terminated, every byte an atomic store after the odd sequence (a reader may be copying
 * it). */
static inline void rdmany_link_store_str(char *dst, size_t cap, const char *src)
{
	size_t i = 0;

	for (; i + 1 < cap && src[i]; i++)
		__atomic_store_n(&dst[i], src[i], __ATOMIC_RELEASE);
	__atomic_store_n(&dst[i], '\0', __ATOMIC_RELEASE);
}

/* The entry for `spec`, made if there is none and a free one is left (its queue pairs 0). g_lock held. */
static inline struct rdmany_link *rdmany_links_get(struct rdmany_link *tab, size_t n, const char *spec,
						   const char *label)
{
	struct rdmany_link *l, *found = NULL;

	/* (plain reads: only writers change an entry, and they hold g_lock) */
	for (l = tab; l < tab + n; l++) {
		if (!strcmp(l->spec, spec))
			return l;
		if (!l->spec[0] && !found)
			found = l;
	}
	if (found) {
		rdmany_link_write_begin(found);
		__atomic_store_n(&found->qps, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&found->rs_qps, 0, __ATOMIC_RELEASE);
		rdmany_link_store_str(found->label, sizeof(found->label), label);
		rdmany_link_store_str(found->spec, sizeof(found->spec), spec);
		rdmany_link_write_end(found);
	}
	return found;
}

/* The entry is emptied. g_lock held. */
static inline void rdmany_links_put(struct rdmany_link *l)
{
	if (!l)
		return;
	rdmany_link_write_begin(l);
	__atomic_store_n(&l->spec[0], '\0', __ATOMIC_RELEASE);
	rdmany_link_write_end(l);
}

/* ---- readers (any thread, no lock) ---- */

/* A whole copy of the entry: 1, or 0 when a writer was at it all along (the entry is being made or emptied). */
static inline int rdmany_link_copy(const struct rdmany_link *l, char *spec, char *label, int *qps, int *rs_qps)
{
	for (int tries = 0; tries < 1000; tries++) {
		unsigned int s = __atomic_load_n(&l->seq, __ATOMIC_ACQUIRE);

		if (s & 1)
			continue;
		for (size_t i = 0; i < RDMANY_LINK_SPEC_MAX; i++)
			spec[i] = __atomic_load_n(&l->spec[i], __ATOMIC_ACQUIRE);
		for (size_t i = 0; i < RDMANY_LINK_LABEL_MAX; i++)
			label[i] = __atomic_load_n(&l->label[i], __ATOMIC_ACQUIRE);
		*qps = __atomic_load_n(&l->qps, __ATOMIC_ACQUIRE);
		*rs_qps = __atomic_load_n(&l->rs_qps, __ATOMIC_ACQUIRE);
		if (__atomic_load_n(&l->seq, __ATOMIC_RELAXED) == s) {
			spec[RDMANY_LINK_SPEC_MAX - 1] = '\0';
			label[RDMANY_LINK_LABEL_MAX - 1] = '\0';
			return 1;
		}
	}
	return 0;
}

/* The entry that `reported` names (rdmany_link_names): 1, its queue pairs in *qps, those of them whose owner reads
 * their statuses in *rs_qps (NULL: not wanted) and its label copied into label[cap]; or 0. Any thread, no lock. */
static inline int rdmany_links_find_rs(struct rdmany_link *tab, size_t n, const char *reported, int *qps, int *rs_qps,
				       char *label, size_t cap)
{
	char spec[RDMANY_LINK_SPEC_MAX], lab[RDMANY_LINK_LABEL_MAX];
	int q, c;

	for (struct rdmany_link *l = tab; l < tab + n; l++)
		if (rdmany_link_copy(l, spec, lab, &q, &c) && spec[0] && rdmany_link_names(spec, reported)) {
			*qps = q;
			if (rs_qps)
				*rs_qps = c;
			snprintf(label, cap, "%s", lab);
			return 1;
		}
	return 0;
}

static inline int rdmany_links_find(struct rdmany_link *tab, size_t n, const char *reported, int *qps, char *label,
				    size_t cap)
{
	return rdmany_links_find_rs(tab, n, reported, qps, NULL, label, cap);
}

#endif /* RDMANY_LINKS_H */
