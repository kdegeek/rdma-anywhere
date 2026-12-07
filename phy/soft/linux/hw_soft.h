/* SPDX-License-Identifier: GPL-2.0-only */
/* hw_soft.h - the software cable (hw_soft.c). */
#ifndef RDMANY_HW_SOFT_H
#define RDMANY_HW_SOFT_H

#include "linkcore.h"

struct soft_lane;

struct soft_pos {
	struct lcore_pos pos;
	struct lcore_ctl ctl;		/* each end is a controller of its own */
	struct soft_pos *peer;
	struct soft_lane *lanes[RDMANY_TB_MAX_LANES];
	bool cabled;			/* the two ends are joined */
	/*
	 * this end tells the other whether it may send a lane's first frame (R1's tie-break), as
	 * the module's XDomain directory does for a host interface; false: it says nothing, as a
	 * Mac or an older module (trials); true in the kernel
	 */
	bool publish;
	bool drop_no_path;		/* a frame toward an end with no path leaves and is dropped;
					 * false: it stays queued in the transmit ring */
	bool hazard;			/* stopping the rings or disabling a path over pending frames stops the
					 * transmit side for good (the stated fault of one family of routers) */
	bool stuck;
	/*
	 * trials: nothing leaves this end's transmit rings while it is set, and frames from the
	 * other end still arrive (a transmit side that has stopped moving with nothing
	 * deactivated); in the kernel only by the testing build's parameter soft_hold
	 * (RDMANY_TESTING: soft_set_hold())
	 */
	bool tx_hold;
	/*
	 * trials: the ring pair of this end's lane on that wire hop out neither sends nor receives
	 * (an AMD router's wedged ring, 2026-11-30): nothing leaves its transmit ring, and frames
	 * toward it stay queued at the other end; 0: none. Its reset clears it. Never set in the kernel
	 */
	u32 wedge_hop;
	/*
	 * trials: the end-to-end flow control between a transmit ring and a receive ring that both
	 * have it is modelled (hw_soft.c: soft_e2e_holds()); never set in the kernel
	 */
	bool e2e_model;
	/*
	 * trials: an AMD host interface's hold (2026-12-01): a lane of this end with its paths, its rings and
	 * end-to-end flow control on its receive ring, whose far end has no lane on its wire hops, stops every
	 * other lane's transmit side at this end (its credit grants cannot leave, and the host interface serves
	 * nothing behind them); its teardown, or a far end that comes, ends it. Never set in the kernel
	 */
	bool hold_model;
	unsigned int peer_back_fail;	/* trials: the next calls of peer_back that fail */
	unsigned int tx_restart_fail;	/* trials: the next calls of tx_restart that fail */
	unsigned long delivered, dropped, paths_off_over_pending, stops_over_pending, peer_backs;
	unsigned long paths_offs;	/* trials: calls of paths_off (a disabled path's teardown) */
	/*
	 * trials: a receive index write that shows the controller more descriptors sends a credit
	 * grant under end-to-end flow control: counted as sent while the lane's paths are up, and as
	 * lost while they are not (it has no transmit path to leave on)
	 */
	unsigned long grants_sent, grants_lost;
	unsigned long tx_restarts;
	/*
	 * The automatic reset's fake controller (soft_ctl_ops): its unbind ends this end's position
	 * as the stock driver's unbind ends a host interface's, the other end seeing its host go;
	 * its reset gives this end's transmit side and control ring back (stuck, tx_hold and
	 * ctl_wedge cleared); its bind brings the position back, and the other end sees its host
	 * again if the cable was in.
	 */
	bool ctl_wedge;			/* trials: the control ring stands with frames pending */
	/*
	 * trials: what the fake controller carries (soft_ctl_ops.carries): its device routers, -1 for
	 * "cannot tell now"; their first one's name. Read where a trial set ctl.by_carry; never set in the
	 * kernel
	 */
	int devices;
	const char *device_name;
	const char *reset_refuse;	/* trials: why it may not be reset (NULL: it may) */
	/* trials: the next calls that fail */
	unsigned int unbind_fail, reset_fail, bind_fail;
	bool was_cabled;		/* the cable was in at the unbind */
	unsigned long unbinds, resets, binds;
};

extern const struct lcore_hw_ops soft_hw_ops;

void soft_pos_setup(struct soft_pos *sp, struct soft_pos *peer, unsigned int index);
unsigned int soft_pump(struct soft_pos *sp);	/* both directions; frames moved */
bool soft_busy(struct soft_pos *sp);		/* a ring of either end runs */
#ifdef RDMANY_TESTING
/* testing builds only (main.c: soft_hold): this end's transmit side held (tx_hold) or let go; its pump is kicked */
void soft_set_hold(struct soft_pos *sp, bool hold);
#endif
/* trials: pull (false) or plug (true) the cable of sp; both ends see their peer go or come back.
 * Never called with a lock of the core's held. */
void soft_cable_set(struct soft_pos *sp, bool plugged);
bool soft_cable_plugged(struct soft_pos *sp);
u32 soft_reg_off(bool tx);			/* offset of a ring's 16-byte register block in its page */
#ifndef __KERNEL__
u8 *soft_lane_slot(struct lcore_lane *ln, bool tx, u32 slot);	/* trials: one slot's bytes */
#endif
/* the environment: make soft_pump(sp) run soon */
void soft_env_kick(struct soft_pos *sp);
/*
 * the environment, for the fake controller's unbind and bind (no lock of the core's held): the
 * position ends as at the stock driver's unbind (kernel: its RDMA device, its slow work, its
 * lanes), and comes back as at a bind and a rescan (kernel: attached, its RDMA device anew); 0 or
 * an errno
 */
void soft_env_unbind(struct soft_pos *sp);
int  soft_env_bind(struct soft_pos *sp);

#endif
