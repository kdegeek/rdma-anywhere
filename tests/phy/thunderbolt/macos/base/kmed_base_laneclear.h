/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * base/kmed_base_laneclear.h - the interface of the lane-clear fix (H4, L15) as the claim before the fix had it:
 * nothing. `make laneclear-base` puts it first (-include) when it builds test_kmed.c against a tree of those
 * sources, so that the fix's scenarios (t_laneclear, t_park_bound, t_keep_admin) run there and show what they
 * catch: the clears do nothing, a claim or a KEEP that keeps is anyone's, the janitor's tick has no bound, and a
 * parked lane is adopted over its previous owner's frames. Never part of a build of the extension.
 */
#ifndef RDMANY_TB_KMED_BASE_LANECLEAR_H
#define RDMANY_TB_KMED_BASE_LANECLEAR_H

#include "../../../../../phy/thunderbolt/macos/kernel/kmed.h"   /* base/ is inside tests/ */

#ifndef RTBM_PARK_TEARDOWN_MS
#define LANECLEAR_BASE 1
#define RTBM_PARK_TEARDOWN_MS 2000u

struct kmed_bufs {
	uint8_t *tx;
	uint8_t *rx;
	const uint8_t *tx_busy;
	const uint8_t *echo_busy;
	struct rtbm_status *page;
};

static inline void kmed_park_clear(struct kmed_lane *k, const struct kmed_bufs *b)
{
	(void)k;
	(void)b;
}

static inline void kmed_done_clear(struct kmed_lane *k, const struct kmed_bufs *b, int tx, uint32_t slot)
{
	(void)k;
	(void)b;
	(void)tx;
	(void)slot;
}

static inline void kmed_sink_clear(const struct kmed_bufs *b, uint32_t slot)
{
	(void)b;
	(void)slot;
}

static inline void kmed_adopt_clear(struct kmed_lane *k, const struct kmed_bufs *b)
{
	(void)k;
	(void)b;
}

/* before the fix KEEP took 0 or 1 from any owner, and the claim check had no administrator's argument */
static inline enum kmed_res rtbm_keep_check(uint64_t keep, int admin)
{
	(void)admin;
	return keep > 1 ? KMED_BAD : KMED_OK;
}
#define rtbm_claim_check(rq, ceiling, max_hop, admin) rtbm_claim_check(rq, ceiling, max_hop)
/* no group of claimers: anyone who opened the service claimed; descriptor rings mapped on any running lane */
static inline enum kmed_res rtbm_group_check(int group_set, int admin, int member)
{
	(void)group_set;
	(void)admin;
	(void)member;
	return KMED_OK;
}

/* a property of another type read as missing; a number cut to 32 bits */
static inline int rtbm_group_read(int present, int is_number, uint64_t value, uint32_t *gid)
{
	*gid = (uint32_t)value;
	return present && is_number ? 1 : 0;
}

static inline enum kmed_res kmed_desc_map_check(const struct kmed_lane *k)
{
	(void)k;
	return KMED_OK;
}
/* and the tick had no clock */
#define kmed_tick(k, now_ms, next_ms) kmed_tick(k, next_ms)
/* names and arguments the tests use that the claim before the fix did not have: the eager claim's flag, the
 * untested-system check's property, the release's clock and its grace (never answered there) */
#define RTBM_CLAIM_EAGER RTBM_CLAIM_OLD
#define rtbm_system_check(major, minor, revision, refuse) rtbm_system_check(major, minor, revision, refuse, 0)
#define kmed_release(k, now_ms, next_ms) kmed_release(k, next_ms)
#define KMED_ACT_GRACE 99
#define RTBM_RELEASE_GRACE_MS 1000u
#endif

#endif /* RDMANY_TB_KMED_BASE_LANECLEAR_H */
