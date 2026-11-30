// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * shim_cxx.cpp - compiled only (make shimcheck): the C++ shell's way of
 * including the link core's header through the Mac kshim.h, and the
 * interface and rule headers, as C++.
 */
#include "kshim.h"
extern "C" {
#include "linkcore.h"
}
#include "rdmany_tb-macos-abi.h"
#include "kmed.h"

/* a back end's table, as the shell will fill it */
static int cxx_lane_alloc(struct lcore_lane *ln) { (void)ln; return 0; }

static const struct lcore_hw_ops cxx_ops = {
	"mac", cxx_lane_alloc, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
	nullptr,                /* tx_restart */
};

unsigned int rtbm_shim_cxx(struct lcore_pos *pos, struct lcore_lane *ln)
{
	unsigned long flags;
	struct kmed_lane k;
	struct rtbm_status st;

	lcore_pos_init(pos, &cxx_ops, nullptr);
	mutex_lock(&pos->lock);
	spin_lock_irqsave(&ln->bell, flags);
	spin_unlock_irqrestore(&ln->bell, flags);
	mutex_unlock(&pos->lock);
	kmed_init(&k);
	kmed_status(&k, &st);
	return lcore_tx_pending(ln) + st.state + min(1u, 2u);
}
