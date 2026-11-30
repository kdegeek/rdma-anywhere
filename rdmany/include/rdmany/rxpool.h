/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rxpool.h - receive areas on a host whose DMA buffers are placed by the system.
 *
 * The transport asks the backend for one receive area per peer slot: `len`
 * bytes at a bus address that is a multiple of `align` (the switch's address
 * trap replaces address bits, the engine's design notes section 5.1). A backend that
 * chooses bus addresses (vfio) maps where it wants. On macOS the system's
 * IOMMU places each DMA buffer; this module turns such buffers into aligned
 * areas, in one of two ways:
 *
 *   RDMANY_RXPOOL_SPLIT     one buffer for the whole endpoint (driver ABI 1),
 *                        allocated once for `nareas` areas and cut into aligned
 *                        pieces; allocated larger by align - page when it does
 *                        not come back aligned;
 *   RDMANY_RXPOOL_PER_AREA  one buffer per area (driver ABI 2), each aligned by
 *                        the host, or here by the same over-allocation.
 *
 * Portable: the macOS backend and the simulation's macOS models use it, so the
 * tests exercise the code the Mac runs.
 */
#ifndef RDMANY_RXPOOL_H
#define RDMANY_RXPOOL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RDMANY_RXPOOL_SPLIT     1
#define RDMANY_RXPOOL_PER_AREA  2
#define RDMANY_RXPOOL_MAX       8

struct rdmany_rxbuf {
	uint8_t *va;              /* start of the usable part in this process */
	uint64_t bus;             /* its bus address */
	size_t len;               /* bytes */
};

struct rdmany_rxpool_ops {
	/* Buffer `index` of at least `len` bytes, zeroed, replacing any earlier
	 * buffer of that index (whose memory and bus address are then gone). The
	 * host is asked for alignment `align` and may not honour it. */
	int (*buf_get)(void *ctx, unsigned index, size_t len, size_t align, struct rdmany_rxbuf *out);
};

struct rdmany_rxpool {
	const struct rdmany_rxpool_ops *ops;
	void *ctx;
	int mode;                 /* RDMANY_RXPOOL_SPLIT or RDMANY_RXPOOL_PER_AREA */
	unsigned nareas;          /* SPLIT: areas in the one buffer; PER_AREA: most buffers (<= RDMANY_RXPOOL_MAX) */
	size_t page;              /* the host's DMA page */
	size_t max_buf;           /* largest buffer the host gives, 0 = no limit */
	const char *who;          /* for messages */
	/* state */
	struct rdmany_rxbuf buf[RDMANY_RXPOOL_MAX];
	uint8_t *area_va[RDMANY_RXPOOL_MAX];
	uint8_t used[RDMANY_RXPOOL_MAX];
	int split_ready;
	size_t split_len, split_align, split_stride;
};

void rdmany_rxpool_init(struct rdmany_rxpool *p, const struct rdmany_rxpool_ops *ops, void *ctx, int mode,
		     unsigned nareas, size_t page, size_t max_buf, const char *who);
/* One area of len bytes at a bus address aligned to align (a power of two). */
int rdmany_rxpool_alloc(struct rdmany_rxpool *p, size_t len, size_t align, void **va, uint64_t *bus);
/* The area is free again; its buffer stays with the host (reused or replaced later). */
void rdmany_rxpool_free(struct rdmany_rxpool *p, void *va);

#ifdef __cplusplus
}
#endif

#endif /* RDMANY_RXPOOL_H */
