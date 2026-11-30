/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * backend.h - what the rdma-anywhere transport needs from a back end.
 *
 * The transport is written for one primitive: stores into a window of the
 * peer's memory, beside a control page of 32-bit registers that says which
 * peers are present and where their receive areas are. One opened instance
 * of that primitive is one struct rdmany_ep. A back end opens it, maps ranges
 * of its window for stores, maps receive memory and gives 32-bit access to
 * the control page.
 *
 * Back ends: the shared-memory simulation (backend_sim.c), and the window
 * emulated over a frame link (backend_link.c) on the simulated cable, on the
 * Thunderbolt link of each host, on routed links and on lanes.
 */
#ifndef RDMANY_BACKEND_H
#define RDMANY_BACKEND_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

struct rdmany_ep;

#define RDMANY_CAP_CHOOSE_BUS   (1u << 0)  /* rx_alloc honours want_bus */
#define RDMANY_CAP_MAP_USER     (1u << 1)  /* rx_map_user exists */
#define RDMANY_CAP_OWN_STORES   (1u << 2)  /* stores go through the backend's wc_copy/fence/uc_store* */
#define RDMANY_CAP_MODELLED     RDMANY_CAP_OWN_STORES    /* the simulation's use of it */
#define RDMANY_CAP_ROTATE_RX    (1u << 3)  /* a message lands slower in memory the receiving core holds in its
					  * cache (Apple Silicon, measured): bounce extents walk the arena */
#define RDMANY_CAP_PROGRESS     (1u << 4)  /* what a peer wrote reaches this host's memory only when `progress` runs
					  * (a link served in software): the transport calls it before it looks */

#define RDMANY_SPEC_MAX         64

struct rdmany_ep_info {
	char spec[RDMANY_SPEC_MAX];  /* backend address: 0000:22:00.0, sim port number */
	uint64_t bar_size;        /* bytes */
	uint32_t dma_page;        /* granularity of DMA mappings, bytes */
	uint32_t caps;            /* RDMANY_CAP_* */
};

struct rdmany_backend_ops {
	const char *name;
	/* Endpoints present on this host; returns their count (at most max). */
	int (*enumerate)(char specs[][RDMANY_SPEC_MAX], int max);
	/* Open one endpoint and hold it (and the bridges above it) in D0. */
	int (*open)(const char *spec, struct rdmany_ep **out);
	void (*close)(struct rdmany_ep *ep);

	/* Control page, BAR offset 0..0xFFF. Slow: answered by the manager. */
	int (*ctl_read32)(struct rdmany_ep *ep, uint32_t off, uint32_t *val);
	int (*ctl_write32)(struct rdmany_ep *ep, uint32_t off, uint32_t val);

	/* Map a BAR range. A page is mapped one way only (docs, section 2). */
	void *(*map_uc)(struct rdmany_ep *ep, uint64_t off, size_t len);
	void *(*map_wc)(struct rdmany_ep *ep, uint64_t off, size_t len);
	void (*unmap)(struct rdmany_ep *ep, void *va, size_t len);

	/* Library-owned receive memory, mapped for DMA by this endpoint. The
	 * bus address is aligned to align. want_bus (0 = any) is honoured only
	 * with RDMANY_CAP_CHOOSE_BUS. The memory comes back zeroed. */
	int (*rx_alloc)(struct rdmany_ep *ep, size_t len, size_t align, uint64_t want_bus,
			void **va, uint64_t *bus);
	void (*rx_free)(struct rdmany_ep *ep, void *va, size_t len, uint64_t bus);

	/* RDMANY_CAP_MAP_USER: map caller memory (whole pages) for DMA at bus. */
	int (*rx_map_user)(struct rdmany_ep *ep, void *va, size_t len, uint64_t bus);
	int (*rx_unmap_user)(struct rdmany_ep *ep, void *va, size_t len, uint64_t bus);
	/* Optional, with RDMANY_CAP_MAP_USER, both or neither: the places the peer may write in caller memory.
	 * rx_open: the transport is about to offer the peer [bus, bus + len), inside caller memory mapped with
	 * rx_map_user, as the place of one message (a credit of direct placement). A backend that applies its
	 * peer's writes itself (backend_link.c, a cable) lets the peer it has now write there until rx_close with
	 * *handle, and nothing else of that memory. 0 with *handle set (never 0), or a negative errno: the
	 * transport then places the message elsewhere (the bounce arena).
	 * rx_close: that receive is done (its message arrived, it was flushed, its channel closed or died): the
	 * place closes, and a write under way into it stops landing. A handle the backend has let go already (its
	 * mapping went, or the peer's process changed) is ignored.
	 * Absent (the card, whose window is hardware): nothing is checked. */
	int (*rx_open)(struct rdmany_ep *ep, uint64_t bus, size_t len, uint64_t *handle);
	void (*rx_close)(struct rdmany_ep *ep, uint64_t handle);

	/* RDMANY_CAP_OWN_STORES only: the simulation's model of the path, or a
	 * host whose device mappings need particular store instructions. */
	void (*wc_copy)(struct rdmany_ep *ep, void *dst, const void *src, size_t n);
	void (*fence)(struct rdmany_ep *ep);
	void (*uc_store64)(struct rdmany_ep *ep, void *dst, uint64_t v);
	void (*uc_store32)(struct rdmany_ep *ep, void *dst, uint32_t v);

	/* RDMANY_CAP_PROGRESS only: bring this host's memory up to date with what
	 * the peers have sent and, with commit, let the stores made so far
	 * leave (such a backend may hold stores back until then, or until a
	 * moment of its own). Safe from several threads. */
	void (*progress)(struct rdmany_ep *ep, int commit);

	/* Optional: sending straight from caller memory. The caller of these
	 * (the verbs layer) holds a send's completion back until tx_done.
	 * mem_note, add 1: the stores the calling thread makes from now until
	 * its tx_mark come from [va, va + len), a registered region that stays
	 * unchanged until tx_done says so: the backend may hand the memory
	 * itself to its link instead of copying. add 0: the region is going
	 * away. Cheap when nothing is to be done.
	 * tx_mark: ends that; returns a mark when frames were queued straight
	 * from the caller's memory, 0 when everything was copied.
	 * tx_done: 1 once everything before `mark` has left this host, 0 not
	 * yet, a negative errno when it never will (link or peer gone). */
	void (*mem_note)(struct rdmany_ep *ep, void *va, size_t len, int add);
	uint64_t (*tx_mark)(struct rdmany_ep *ep);
	int (*tx_done)(struct rdmany_ep *ep, uint64_t mark);
};

struct rdmany_ep {
	const struct rdmany_backend_ops *ops;
	struct rdmany_ep_info info;
};

extern const struct rdmany_backend_ops rdmany_backend_shm;
extern const struct rdmany_backend_ops rdmany_backend_sim;     /* write window over a simulated frame link */
extern const struct rdmany_backend_ops rdmany_backend_sim_route;    /* the same over virtual links: several hosts, relays */
extern const struct rdmany_backend_ops rdmany_backend_sim_lanes;    /* the same over several simulated lanes as one link */
#ifdef __linux__
extern const struct rdmany_backend_ops rdmany_backend_tb;        /* write window over a Thunderbolt cable (rdmany_tb module) */
extern const struct rdmany_backend_ops rdmany_backend_tb_route;       /* the same over virtual links: several hosts and relays */
extern const struct rdmany_backend_ops rdmany_backend_tb_lanes;       /* the same over the ring pairs of a cable (or cables) as one link */
#endif
#ifdef __APPLE__
extern const struct rdmany_backend_ops rdmany_backend_tb;        /* write window over a Thunderbolt cable (TBDirect kext) */
extern const struct rdmany_backend_ops rdmany_backend_tb_route;       /* the same over virtual links: several Macs and relays */
extern const struct rdmany_backend_ops rdmany_backend_tb_lanes;       /* the same over the two ring pairs of a cable as one link (kext 0.3.0) */
#endif

/* The backend named by RDMANY_BACKEND ("shm", "sim", "sim-route", "sim-lanes",
 * "tb", "tb-route", "tb-lanes"); by default the simulation when RDMANY_SIM is set, else
 * "tb", the cable. */
const struct rdmany_backend_ops *rdmany_backend_default(void);

/* ---- stores through a window ------------------------------------------- */

static inline void rdmany_arch_fence(void)
{
#if defined(__x86_64__) || defined(__i386__)
	_mm_sfence();
#elif defined(__aarch64__)
	__asm__ volatile("dsb st" ::: "memory");
#else
	__sync_synchronize();
#endif
}

static inline void rdmany_arch_pause(void)
{
#if defined(__x86_64__) || defined(__i386__)
	_mm_pause();
#elif defined(__aarch64__)
	__asm__ volatile("isb");
#endif
}

/* Payload copy into a write-combining mapping. */
static inline void rdmany_wc_copy(struct rdmany_ep *ep, void *dst, const void *src, size_t n)
{
	if (__builtin_expect(ep->info.caps & RDMANY_CAP_MODELLED, 0))
		ep->ops->wc_copy(ep, dst, src, n);
	else
		memcpy(dst, src, n);
}

/* Drain the write-combining buffers: what was copied is ordered before the
 * next uncached store. */
static inline void rdmany_fence(struct rdmany_ep *ep)
{
	if (__builtin_expect(ep->info.caps & RDMANY_CAP_MODELLED, 0))
		ep->ops->fence(ep);
	else
		rdmany_arch_fence();
}

/* One 64-bit store through an uncached mapping: one packet on the wire. */
static inline void rdmany_uc_store64(struct rdmany_ep *ep, void *dst, uint64_t v)
{
	if (__builtin_expect(ep->info.caps & RDMANY_CAP_MODELLED, 0))
		ep->ops->uc_store64(ep, dst, v);
	else
		*(volatile uint64_t *)dst = v;
}

static inline void rdmany_uc_store32(struct rdmany_ep *ep, void *dst, uint32_t v)
{
	if (__builtin_expect(ep->info.caps & RDMANY_CAP_MODELLED, 0))
		ep->ops->uc_store32(ep, dst, v);
	else
		*(volatile uint32_t *)dst = v;
}

/* Before a look at memory a peer writes: nothing on a host where a device
 * writes it. */
static inline void rdmany_progress(struct rdmany_ep *ep, int commit)
{
	if (__builtin_expect(ep->info.caps & RDMANY_CAP_PROGRESS, 0))
		ep->ops->progress(ep, commit);
}

/* Read of this host's own memory that a peer writes by DMA. Acquire: what the peer wrote before this word (a
 * record's payload, a credit's extent, a header's fields) is seen once the word is, and what this thread does
 * after it (copying the payload out, writing into the extent) is not moved before it.
 * On a cable the "DMA" is a thread of this process: the link's helper thread, or another application thread whose
 * progress call won the backend's lock (backend_link.c: tb_apply copies the data, then stores the record or credit
 * with release order). A relaxed load did not pair with that store: on arm64 (every Mac) the payload's loads could
 * be satisfied before the record's, and a message whose record was seen could be read with bytes of the message
 * before it; in C11 terms the payload read raced with the copy (ThreadSanitizer reported it). On x86-64 an acquire
 * load is the plain MOV it was. On arm64 it is LDAR, or LDAPR where the target has RCpc (Apple's cores do), which
 * orders the later loads after it and costs little on a poll that finds nothing. */
static inline uint64_t rdmany_load64(const void *p)
{
	return __atomic_load_n((const uint64_t *)p, __ATOMIC_ACQUIRE);
}

static inline uint32_t rdmany_load32(const void *p)
{
	return __atomic_load_n((const uint32_t *)p, __ATOMIC_ACQUIRE);
}

#ifdef __cplusplus
}
#endif

#endif /* RDMANY_BACKEND_H */
