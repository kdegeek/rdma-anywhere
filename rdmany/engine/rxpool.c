// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * rxpool.c - receive areas carved from system-placed DMA buffers (rxpool.h).
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "rdmany/rxpool.h"

static size_t round_up(size_t v, size_t a)
{
	return (v + a - 1) & ~(a - 1);
}

void rdmany_rxpool_init(struct rdmany_rxpool *p, const struct rdmany_rxpool_ops *ops, void *ctx, int mode,
		     unsigned nareas, size_t page, size_t max_buf, const char *who)
{
	memset(p, 0, sizeof(*p));
	p->ops = ops;
	p->ctx = ctx;
	p->mode = mode;
	p->nareas = nareas < 1 ? 1 : nareas > RDMANY_RXPOOL_MAX ? RDMANY_RXPOOL_MAX : nareas;
	p->page = page ? page : 4096;
	p->max_buf = max_buf;
	p->who = who ? who : "rdmany";
}

/* Buffer `index` holding `len` bytes at an aligned bus address; *skip is where
 * the aligned part starts. Asks once for len, and once more for len + align -
 * page when the first answer is not aligned. */
static int get_aligned(struct rdmany_rxpool *p, unsigned index, size_t len, size_t align, size_t *skip)
{
	struct rdmany_rxbuf *b = &p->buf[index];
	int rc;

	if (p->max_buf && len > p->max_buf) {
		fprintf(stderr, "%s: receive areas need a DMA buffer of %zu bytes, the driver gives at most %zu "
			"(fewer or smaller areas: RDMANY_BOUNCE_LOG2)\n", p->who, len, p->max_buf);
		return -E2BIG;
	}
	if ((rc = p->ops->buf_get(p->ctx, index, len, align, b)))
		return rc;
	if (b->bus & (align - 1)) {
		size_t more = len + align - p->page;
		if (p->max_buf && more > p->max_buf) {
			fprintf(stderr, "%s: DMA buffer at bus 0x%llx is not aligned to 0x%zx and %zu bytes exceed the "
				"driver's %zu (RDMANY_BOUNCE_LOG2 smaller)\n", p->who, (unsigned long long)b->bus, align,
				more, p->max_buf);
			return -E2BIG;
		}
		if ((rc = p->ops->buf_get(p->ctx, index, more, align, b)))
			return rc;
	}
	*skip = round_up((size_t)b->bus, align) - (size_t)b->bus;
	if (*skip + len > b->len) {
		fprintf(stderr, "%s: DMA buffer of %zu bytes at bus 0x%llx holds no aligned %zu bytes\n", p->who, b->len,
			(unsigned long long)b->bus, len);
		return -ENOMEM;
	}
	return 0;
}

static int split_alloc(struct rdmany_rxpool *p, size_t len, size_t align, void **va, uint64_t *bus)
{
	int any_used = 0;
	for (unsigned k = 0; k < p->nareas; k++)
		any_used |= p->used[k];
	if (p->split_ready && !any_used && (len != p->split_len || align != p->split_align))
		p->split_ready = 0;               /* nothing handed out: cut again for the new shape */
	if (!p->split_ready) {
		size_t skip = 0;
		size_t stride = round_up(round_up(len, p->page), align);
		int rc = get_aligned(p, 0, stride * p->nareas, align, &skip);
		if (rc)
			return rc;
		for (unsigned k = 0; k < p->nareas; k++)
			p->area_va[k] = p->buf[0].va + skip + k * stride;
		p->split_len = len;
		p->split_align = align;
		p->split_stride = stride;
		p->split_ready = 1;
	}
	if (len > p->split_stride || (p->split_align & (align - 1))) {
		fprintf(stderr, "%s: a receive area of %zu bytes aligned to 0x%zx does not fit the cut of %zu bytes\n",
			p->who, len, align, p->split_stride);
		return -EINVAL;
	}
	for (unsigned k = 0; k < p->nareas; k++) {
		if (p->used[k])
			continue;
		p->used[k] = 1;
		size_t off = (size_t)(p->area_va[k] - p->buf[0].va);
		*va = p->area_va[k];
		*bus = p->buf[0].bus + off;
		memset(*va, 0, len);
		return 0;
	}
	fprintf(stderr, "%s: all %u receive areas of the DMA buffer are in use\n", p->who, p->nareas);
	return -ENOSPC;
}

static int per_area_alloc(struct rdmany_rxpool *p, size_t len, size_t align, void **va, uint64_t *bus)
{
	for (unsigned k = 0; k < p->nareas; k++) {
		if (p->used[k])
			continue;
		size_t skip = 0;
		int rc = get_aligned(p, k, round_up(len, p->page), align, &skip);
		if (rc)
			return rc;
		p->used[k] = 1;
		p->area_va[k] = p->buf[k].va + skip;
		*va = p->area_va[k];
		*bus = p->buf[k].bus + skip;
		memset(*va, 0, len);
		return 0;
	}
	fprintf(stderr, "%s: all %u DMA buffers are in use\n", p->who, p->nareas);
	return -ENOSPC;
}

int rdmany_rxpool_alloc(struct rdmany_rxpool *p, size_t len, size_t align, void **va, uint64_t *bus)
{
	if (!align)
		align = p->page;
	if (align & (align - 1))
		return -EINVAL;
	if (align < p->page)
		align = p->page;
	return p->mode == RDMANY_RXPOOL_SPLIT ? split_alloc(p, len, align, va, bus) : per_area_alloc(p, len, align, va, bus);
}

void rdmany_rxpool_free(struct rdmany_rxpool *p, void *va)
{
	for (unsigned k = 0; k < p->nareas; k++)
		if (p->used[k] && p->area_va[k] == va)
			p->used[k] = 0;
}
