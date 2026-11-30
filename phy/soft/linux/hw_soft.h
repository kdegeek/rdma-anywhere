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
	bool drop_no_path;		/* a frame toward an end with no path leaves and is dropped;
					 * false: it stays queued in the transmit ring */
	bool hazard;			/* stopping the rings or disabling a path over pending frames stops the
					 * transmit side for good (the stated fault of one family of routers) */
	bool stuck;
	/*
	 * trials: nothing leaves this end's transmit rings while it is set, and frames from the
	 * other end still arrive (a transmit side that has stopped moving with nothing
	 * deactivated); never set in the kernel
	 */
	bool tx_hold;
	/*
	 * trials: the end-to-end flow control between a transmit ring and a receive ring that both
	 * have it is modelled (hw_soft.c: soft_e2e_holds()); never set in the kernel
	 */
	bool e2e_model;
	unsigned int peer_back_fail;	/* trials: the next calls of peer_back that fail */
	unsigned int tx_restart_fail;	/* trials: the next calls of tx_restart that fail */
	unsigned long delivered, dropped, paths_off_over_pending, stops_over_pending, peer_backs;
	unsigned long tx_restarts;
	/*
	 * The automatic reset's fake controller (soft_ctl_ops): its unbind ends this end's position
	 * as the stock driver's unbind ends a host interface's, the other end seeing its host go;
	 * its reset gives this end's transmit side and control ring back (stuck, tx_hold and
	 * ctl_wedge cleared); its bind brings the position back, and the other end sees its host
	 * again if the cable was in.
	 */
	bool ctl_wedge;			/* trials: the control ring stands with frames pending */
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
/* trials: pull (false) or plug (true) the cable of sp; both ends see their peer go or come back.
 * Never called with a lock of the core's held. */
void soft_cable_set(struct soft_pos *sp, bool plugged);
bool soft_cable_plugged(struct soft_pos *sp);
u32 soft_reg_off(bool tx);			/* offset of a ring's 16-byte register block in its page */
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
