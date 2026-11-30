/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * ctlpage.h - the control page of a window (backend.h).
 *
 * Offsets 0..0xFFF of a window. Registers are 32-bit, little-endian. The
 * back end that serves the window answers them: the simulation keeps the
 * table in shared memory, the link back end (backend_link.c) answers from
 * what its link knows of the peer.
 */
#ifndef RDMANY_CTLPAGE_H
#define RDMANY_CTLPAGE_H

#include <stdint.h>

#define RDMANY_CTL_SIZE            0x1000u

#define RDMANY_CTL_MAGIC           0x000u   /* ro: RDMANY_CTL_MAGIC_VALUE */
#define RDMANY_CTL_VERSION         0x004u   /* ro: major << 16 | minor */
#define RDMANY_CTL_PORT            0x008u   /* ro: 7:0 card port, 15:8 fabric */
#define RDMANY_CTL_GENERATION      0x00Cu   /* ro: changes when the manager starts */
#define RDMANY_CTL_LAYOUT          0x010u   /* ro: 7:0 window log2, 15:8 slots, 23:16 block log2 */
#define RDMANY_CTL_LINK            0x014u   /* ro: this port's link */
#define RDMANY_CTL_EVENTS          0x018u   /* ro: counts changes of any PEER_STATE */
#define RDMANY_CTL_HOST_STATE      0x01Cu   /* rw: bit 0 library attached */
#define RDMANY_CTL_SCRATCH         0x020u   /* rw: echo */

#define RDMANY_CTL_PEER_BASE       0x100u
#define RDMANY_CTL_PEER_STRIDE     0x20u
#define RDMANY_CTL_PEER(k, reg)    (RDMANY_CTL_PEER_BASE + RDMANY_CTL_PEER_STRIDE * (uint32_t)(k) + (reg))
#define RDMANY_PEER_PORT           0x00u    /* ro: card port of the peer, RDMANY_PEER_NONE if empty */
#define RDMANY_PEER_STATE          0x04u    /* ro: RDMANY_PS_* */
#define RDMANY_PEER_RX_ADDR_LO     0x08u    /* rw: bus address of my receive area for this peer */
#define RDMANY_PEER_RX_ADDR_HI     0x0Cu    /* rw */
#define RDMANY_PEER_RX_CTRL        0x10u    /* rw: 7:0 size log2, bit 31 commit; 0 withdraws */

#define RDMANY_CTL_MAGIC_VALUE     0x434D4452u      /* bytes "RDMC" */
#define RDMANY_CTL_VERSION_VALUE   0x00010000u
/* Peer slots a control page can hold: every entry from RDMANY_CTL_PEER_BASE to the page's end (120). The manager
 * announces how many it serves (LAYOUT); the library accepts any number the page holds. */
#define RDMANY_CTL_MAX_SLOTS       ((RDMANY_CTL_SIZE - RDMANY_CTL_PEER_BASE) / RDMANY_CTL_PEER_STRIDE)
#define RDMANY_PEER_NONE           0xFFFFFFFFu

#define RDMANY_LINK_SPEED(v)       ((v) & 0xFu)          /* 1 = 2.5, 2 = 5, 3 = 8, 4 = 16 GT/s */
#define RDMANY_LINK_WIDTH(v)       (((v) >> 4) & 0x3Fu)
#define RDMANY_LINK_CLOCK_MODE(v)  (((v) >> 12) & 0x3u)
#define RDMANY_LINK_UP             (1u << 16)
#define RDMANY_LINK_CLEAN          (1u << 17)  /* the link passes the manager's link rule (speed and clocking mode);
					     * NOT a verdict from error counters: none is read */

#define RDMANY_PS_PRESENT          (1u << 0)   /* peer admitted, link up */
#define RDMANY_PS_LINKS_CLEAN      (1u << 1)   /* both links pass the link rule (no error counter is read) */
#define RDMANY_PS_PEER_REGISTERED  (1u << 2)   /* the peer registered an area for me */
#define RDMANY_PS_REGISTERED       (1u << 3)   /* my registration for this peer is accepted */
#define RDMANY_PS_WINDOW           (1u << 4)   /* my stores to this window reach the peer's area */
#define RDMANY_PS_REVERSE          (1u << 5)   /* the peer's stores reach my area */
#define RDMANY_PS_REFUSAL(v)       (((v) >> 8) & 0xFu)
#define RDMANY_REFUSE_ALIGN        1u
#define RDMANY_REFUSE_SIZE         2u
#define RDMANY_REFUSE_LINK         3u
#define RDMANY_REFUSE_NO_BUS       4u
#define RDMANY_REFUSE_TABLE_FULL   5u

#define RDMANY_RX_COMMIT           (1u << 31)

/* BAR layout (the engine's design notes, section 4): window k at (k + 1) << window_log2. */
#define RDMANY_WINDOW_OFFSET(k, window_log2)  ((uint64_t)((k) + 1) << (window_log2))

#endif /* RDMANY_CTLPAGE_H */
