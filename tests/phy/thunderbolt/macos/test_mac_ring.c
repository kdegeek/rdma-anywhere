/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * test_mac_ring.c - the sequences the Mac extension will run in ring mode,
 * against the Linux link core compiled in place (rdmany/kernel/linux/
 * rdmany_tb/core.c, with the user-level model's kshim.h), over a simulated
 * ring pair of this file's own behind the hardware functions.
 *
 * The simulated back end is written as the Mac's is (hw_mac.cpp, NOTES.md):
 * one service holds one ring pair; the queues start in rings_start
 * and the paths are activated in paths_on (the core's order, R4), with the
 * paths-first order as the fallback when a queue refuses to start before its
 * paths (`queue_needs_paths`) and as a setting of its own (`paths_first`: a
 * back end that always activates the paths first, to show the frames that
 * order lets land during the claim's posting); the paths are deactivated inside
 * rings_stop (the installed extension's order) and paths_off only records;
 * the descriptor memory exists once the rings are started; once the lane's
 * "link gone" flag is set the back end touches no register and reports
 * nothing pending; idx_read reports as the controller's half the earlier of
 * the index and the first descriptor not marked done.
 * The simulated controller behaves as a Mac's: a frame toward a host with no
 * path leaves and is dropped (or, with `hold`, stays queued: the question F4),
 * a descriptor address outside the lane's buffers is counted as the IOMMU
 * fault it would be (a panic on a Mac), and with `lead` the index moves before
 * the done mark is written (seen on the bench).
 *
 * The "shell_*" functions are what the C++ shell is to do around the core.
 * Where the core does not do what the design needs, the test shows it and
 * says so in a comment beginning "CORE:".
 */
#include "linkcore.h"
#include "../../../../phy/thunderbolt/macos/kernel/rdmany_tb-macos-abi.h"

#if defined(LANECLEAR_BASE) && !defined(RTBM_PARK_TEARDOWN_MS)
#define RTBM_PARK_TEARDOWN_MS 2000u     /* `make laneclear-base`: the header before the fix lacks it */
#endif

int kshim_quiet = 1, kshim_warns, kshim_infos;
char kshim_lines[KSHIM_LINES][1024];
unsigned int kshim_nlines;
const char *kshim_watch;
unsigned int kshim_watched;
/* the Mac's values: a lost lane goes at once (the back end reports nothing pending), no verdict on a
 * stuck controller nor on a stalled transmit side in this version, no restart of a kept transmit ring */
unsigned int lcore_lost_teardown_ms;
unsigned int lcore_stuck_ms;
unsigned int lcore_stall_ms;
int lcore_restart_tx;
int lcore_keep_one;            /* as the shell: 0, off */
#ifndef LANECLEAR_BASE
int lcore_auto_reset;          /* as the shell: 0, off */
#else                        /* `make laneclear-base`: the core before the fix said unsigned, and had neither E nor R1's tie-break */
unsigned int lcore_auto_reset;
#define LCORE_KEEP_ONE_GRACE_MS 0
#define LCORE_TIEBREAK_MS 0
#endif
int lcore_rx_last_after_paths; /* as the shell sets this option of the link core: 0, off; the shell's claim does it itself */
int lcore_lanes_max;           /* as the shell sets this option of the link core: 0, no cap at every position */
int lcore_keep_alone = 1;      /* as the shell: the Linux default, inert where keep_one acts nowhere */
unsigned int lcore_keep_one_grace_ms = LCORE_KEEP_ONE_GRACE_MS; /* as the shell: a drained lane a sink for the grace */
unsigned int lcore_tiebreak = 1, lcore_tiebreak_ms = LCORE_TIEBREAK_MS; /* as the shell: the Linux defaults; no Mac position
							 * says it may not send first (no peer_listens) */

static int checks, failures;
static unsigned int next_id = 1, port_events;
static u64 model_now = 1;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; \
	fprintf(stderr, "FAIL %s:%d: ", __func__, __LINE__); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* ---- what happened, in order ------------------------------------------------------------------ */

enum { EV_ALLOC = 1, EV_FREE, EV_START, EV_STOP, EV_PATHS_ON, EV_PATHS_OFF, EV_IDX_READ, EV_IDX_WRITE,
       EV_ZAP_REGS, EV_ZAP_ALL, EV_SHELL_UNMAP, EV_PATHS_ACT, EV_RX_IDX_WRITE };
static struct { int what, end; } evs[1 << 16];
static unsigned int nev;

static void ev_add(int what, int end)
{
	if (nev < sizeof(evs) / sizeof(evs[0])) {
		evs[nev].what = what;
		evs[nev].end = end;
		nev++;
	}
}

static int ev_find(int what, int end, unsigned int from)
{
	unsigned int i;

	for (i = from; i < nev; i++)
		if (evs[i].what == what && evs[i].end == end)
			return (int)i;
	return -1;
}

static unsigned int ev_count(int what, int end, unsigned int from)
{
	unsigned int i, n = 0;

	for (i = from; i < nev; i++)
		n += evs[i].what == what && evs[i].end == end;
	return n;
}

/* ---- the simulated controller and the Mac back end --------------------------------------------- */

struct sim_lane {
	struct lcore_lane *ln;
	struct rdmany_tb_desc *txd, *rxd;
	u32 size;
	u32 tx_word, rx_word;           /* the register pages' index words as software stored them */
	u32 tx_cons, rx_prod;           /* the controller's halves */
	u32 tx_seen, rx_seen;           /* the back end: the controller's halves it reported last */
	int unmarked;                   /* `lead`: a transmit descriptor moved, its done mark not yet written */
	bool running, paths;
	bool paths_first_used;          /* the fallback ran: the paths were activated before the queues started */
	bool gone;                      /* the back end's "link gone" flag, set under the bell */
	u32 last_tx_sw, last_rx_sw;     /* the software halves the back end saw last */
	u64 tx_base, rx_base, tx_len, rx_len;
	uint8_t *txb, *rxb;             /* the buffers' bytes (what an adopter maps) */
};

struct mac {                            /* one end: a service of the extension and its position */
	struct lcore_pos pos;
	struct lcore_ctl ctl;
	struct mac *peer;
	struct sim_lane *sl;            /* the service's one ring pair */
	struct lcore_lane *ln;            /* the owner's lane, as the shell holds it */
	int idx;
	bool cabled;
	bool hold;                      /* frames toward an end with no path stay queued instead of leaving */
	bool lead;                      /* the controller's index moves before the done mark is written */
	bool naive_idx;                 /* a back end that reports the index alone */
	bool paths_first;               /* a paths-first back end: the paths activated in rings_start */
	bool queue_needs_paths;         /* the family refuses to start a queue whose paths are not active yet */
	bool paths_fail;                /* the family refuses the paths' activation */
	u32 ans_rx_tail, ans_rx_head;   /* the receive indexes the shell's claim answered */
	u32 ans_prelast_rx_tail;             /* an answer the shell does not give, kept to compare: the kernel's tail
					 * before the last post */
	u32 reaped;                     /* frames the claim's own posts reaped before the paths (the fallback's log) */
	u32 rx_at_paths;                /* the receive index shown to the controller when paths_on was called */
	unsigned long pre_paths;        /* the pumped peer's frames delivered when the claim enabled the paths */
	u32 rx_start_at;                /* the receive ring's software index as the family leaves it at its start */
	unsigned int crc_next;          /* frames this end sends next that arrive damaged */
	u32 family_holds;               /* a wire hop the family gave another driver */
	bool regs_mapped;               /* the owner's process holds a writable map of the register pages */
	unsigned int armed;             /* the janitor's last arming */
	u32 p_txh;                      /* the owner's process, once it drives the transmit ring */
	unsigned long delivered, dropped, stops_over_pending, stops_unmarked, iommu_faults, touched_gone,
		      reads_gone, stray_stores;
	/* H4: a region the owner's process registered (MEM_REG), which descriptors may name at trust 1 and 2,
	 * and the clears the core asked of the back end */
	u64 reg_base, reg_len;
	uint8_t *reg;
	bool pump_in_clear;             /* the peer's frames move right after the receive buffer's whole clear */
	unsigned int clears_whole, clears_part;
	/* the shell's bound on a park whose frames do not leave (ringParkBound) */
	u32 park_lane, park_pending, park_expired;
	u64 park_since;
};

static struct mac *mac_of(struct lcore_pos *pos)
{
	return container_of(pos, struct mac, pos);
}

static int be_lane_alloc(struct lcore_lane *ln)
{
	struct mac *m = mac_of(ln->pos);
	struct sim_lane *sl;

	ev_add(EV_ALLOC, m->idx);
	if (m->sl)
		return -EBUSY;          /* the service's ring pair is held */
	if (ln->hop_out == m->family_holds)
		return -EBUSY;          /* the family refused the exact wire hop */
	sl = calloc(1, sizeof(*sl));
	sl->txd = calloc(ln->ring_size, sizeof(struct rdmany_tb_desc));
	sl->rxd = calloc(ln->ring_size, sizeof(struct rdmany_tb_desc));
	sl->size = ln->ring_size;
	sl->tx_base = 0x1000000000ull * (u64)(m->idx + 1);
	sl->rx_base = sl->tx_base + 0x100000000ull;
	sl->tx_len = (u64)ln->tx_chunks * ln->chunk_bytes;
	sl->rx_len = (u64)ln->rx_chunks * ln->chunk_bytes;
	sl->txb = calloc(1, sl->tx_len);        /* hw_mac.cpp zeroes its buffers at allocation */
	sl->rxb = calloc(1, sl->rx_len);
	sl->unmarked = -1;
	sl->ln = ln;
	ln->hw = sl;
	m->sl = sl;
	ln->tx_ring = ln->rx_ring = 2;
	/* ktx.d and krx.d are not set here: on a Mac the descriptor memory exists once the rings started */
	return 0;
}

static void be_lane_free(struct lcore_lane *ln)
{
	struct mac *m = mac_of(ln->pos);
	struct sim_lane *sl = ln->hw;

	ev_add(EV_FREE, m->idx);
	if (!sl)
		return;
	free(sl->txd);
	free(sl->rxd);
	free(sl->txb);
	free(sl->rxb);
	free(sl);
	m->sl = NULL;
	ln->hw = NULL;
}

/* the router programmed for the lane's paths (tb_Path_activateSynchronous, receive then transmit) */
static int be_activate(struct mac *m, struct sim_lane *sl)
{
	if (m->paths_fail)
		return -EIO;
	if (!sl->paths)
		ev_add(EV_PATHS_ACT, m->idx);
	sl->paths = true;
	return 0;
}

static int be_rings_start(struct lcore_lane *ln)
{
	struct mac *m = mac_of(ln->pos);
	struct sim_lane *sl = ln->hw;

	ev_add(EV_START, m->idx);
	if (sl->gone)
		return -ENETDOWN;
	if (m->paths_first && be_activate(m, sl))
		return -EIO;            /* the paths-first back end: the paths first */
	if (m->queue_needs_paths && !sl->paths) {
		/* hw_mac.cpp: a queue that refuses to start before its paths gets them first, then starts */
		sl->paths_first_used = true;
		if (be_activate(m, sl))
			return -EIO;
	}
	sl->running = true;
	sl->rx_word = sl->rx_prod = sl->rx_seen = m->rx_start_at % sl->size;
	ln->ktx.d = sl->txd;
	ln->krx.d = sl->rxd;
	return 0;
}

static void be_rings_stop(struct lcore_lane *ln)
{
	struct mac *m = mac_of(ln->pos);
	struct sim_lane *sl = ln->hw;

	ev_add(EV_STOP, m->idx);
	/* what the controller really holds, whatever was reported */
	if ((sl->tx_word >> 16) % sl->size != sl->tx_cons)
		m->stops_over_pending++;
	if (sl->unmarked >= 0)
		m->stops_unmarked++;
	/* the installed extension's order: queues stopped, given back, then the paths deactivated */
	sl->running = false;
	sl->paths = false;
}

static int be_paths_on(struct lcore_lane *ln)
{
	struct mac *m = mac_of(ln->pos);
	struct sim_lane *sl = ln->hw;

	ev_add(EV_PATHS_ON, m->idx);
	m->rx_at_paths = sl->rx_word & 0xFFFF;
	if (sl->gone)
		return -ENETDOWN;
	return be_activate(m, sl);      /* nothing left to do after the fallback, or with the paths-first back end */
}

static int be_paths_off(struct lcore_lane *ln)
{
	ev_add(EV_PATHS_OFF, mac_of(ln->pos)->idx);
	return 0;               /* deactivated inside rings_stop, after the queues */
}

/* hw_mac.cpp's hw_held_from: the earliest position the controller may still hold, the index or the first descriptor in
 * a window of at most 8 (RTBM_IDX_WINDOW) just behind it that carries the posted bit without the done mark; the window
 * never reaches the positions the software owns beyond its index `sw`. (The walk does not start from the half reported
 * last, as the back end's does not: a sink's re-posted descriptors would then hold the report back, and with it the
 * orphans' release, t_laneclear_ring.) */
static u32 be_first_unmarked(const struct rdmany_tb_desc *d, u32 sw, u32 idx, u32 size)
{
	u32 behind = (idx + size - sw) % size;
	u32 cap = behind ? behind - 1 : size - 1;
	u32 k = cap < 8 ? cap : 8;
	u32 c = (idx + size - k) % size;

	for (; c != idx; c = (c + 1) % size) {
		u32 w = READ_ONCE(d[c].word);

		if ((w & RDMANY_TB_D_POSTED) && !(w & RDMANY_TB_D_DONE))
			return c;
	}
	return idx;
}

static u32 be_idx_read(struct lcore_lane *ln, bool tx)
{
	struct mac *m = mac_of(ln->pos);
	struct sim_lane *sl = ln->hw;
	u32 size = sl->size, sw, c;

	ev_add(EV_IDX_READ, m->idx);
	if (sl->gone) {
		/* no register access once the link is gone: nothing pending, the frames die with the link */
		m->reads_gone++;
		return tx ? (sl->last_tx_sw << 16) | sl->last_tx_sw : sl->last_rx_sw | (sl->last_rx_sw << 16);
	}
	if (tx) {
		sw = (sl->tx_word >> 16) % size;
		c = m->naive_idx ? sl->tx_cons : be_first_unmarked(sl->txd, sw, sl->tx_cons, size);
		sl->tx_seen = c;
		sl->last_tx_sw = sw;
		return (sw << 16) | c;
	}
	sw = (sl->rx_word & 0xFFFF) % size;
	c = m->naive_idx ? sl->rx_prod : be_first_unmarked(sl->rxd, sw, sl->rx_prod, size);
	sl->rx_seen = c;
	sl->last_rx_sw = sw;
	return sw | (c << 16);
}

static void be_idx_write(struct lcore_lane *ln, bool tx, u32 word)
{
	struct mac *m = mac_of(ln->pos);
	struct sim_lane *sl = ln->hw;

	ev_add(EV_IDX_WRITE, m->idx);
	if (sl->gone) {
		m->touched_gone++;
		return;
	}
	if (tx) {
		sl->tx_word = word;
		sl->last_tx_sw = (word >> 16) % sl->size;
	} else {
		ev_add(EV_RX_IDX_WRITE, m->idx);
		sl->rx_word = word;
		sl->last_rx_sw = (word & 0xFFFF) % sl->size;
	}
}

static u64 be_slot_addr(struct lcore_lane *ln, bool tx, u32 slot)
{
	struct sim_lane *sl = ln->hw;

	return (tx ? sl->tx_base : sl->rx_base) + (u64)slot * RDMANY_TB_FRAME;
}

static u32 be_iommu(struct lcore_pos *pos)
{
	return RDMANY_TB_IOMMU_TRANSLATED;      /* the port's IOMMU on Apple silicon */
}

static void pump_dir(struct mac *m);

#ifndef LANECLEAR_BASE
/* hw_mac.cpp's be_buf_clear (H4): the bytes of the lane's own buffer in [addr, addr + len), len 0 the whole of
 * it; a registered region is never touched. `pump_in_clear`: the peer's frames move right after a whole clear of the
 * receive buffer, as frames landing while the core clears it */
static void be_buf_clear(struct lcore_lane *ln, bool tx, u64 addr, u32 len)
{
	struct mac *m = mac_of(ln->pos);
	struct sim_lane *sl = ln->hw;
	u64 base = tx ? sl->tx_base : sl->rx_base, blen = tx ? sl->tx_len : sl->rx_len, from, to;
	uint8_t *b = tx ? sl->txb : sl->rxb;

	if (!len) {
		m->clears_whole++;
		memset(b, 0, blen);
		if (!tx && m->pump_in_clear && m->peer)
			pump_dir(m->peer);
		return;
	}
	m->clears_part++;
	from = addr > base ? addr : base;
	to = addr + len < base + blen ? addr + len : base + blen;
	if (from < to)
		memset(b + (from - base), 0, to - from);
}
#endif

static const struct lcore_hw_ops mac_ops = {
	.name = "mac-model",
	.lane_alloc = be_lane_alloc,
	.lane_free = be_lane_free,
	.rings_start = be_rings_start,
	.rings_stop = be_rings_stop,
	.paths_on = be_paths_on,
	.paths_off = be_paths_off,
	.peer_back = NULL,              /* the Mac: the service ends with the link; a lost lane never comes back */
	.idx_read = be_idx_read,
	.idx_write = be_idx_write,
	.slot_addr = be_slot_addr,
	.iommu = be_iommu,
	.tx_restart = NULL,             /* the Mac: no restart_tx (Linux's AMD policy) */
#ifndef LANECLEAR_BASE
	.buf_clear = be_buf_clear,      /* H4; `make laneclear-base` builds without it, against the core before */
#endif
};

/* the bytes behind a device address of m's: its lane's buffers or its process's registered region, `len` of them; NULL:
 * not mapped for the controller (an IOMMU fault, a panic on a Mac) */
static uint8_t *sim_bytes(struct mac *m, struct sim_lane *sl, bool tx, u64 addr, u32 len)
{
	u64 base = tx ? sl->tx_base : sl->rx_base, blen = tx ? sl->tx_len : sl->rx_len;

	if (addr >= base && addr + len <= base + blen)
		return (tx ? sl->txb : sl->rxb) + (addr - base);
	if (m->reg && addr >= m->reg_base && addr + len <= m->reg_base + m->reg_len)
		return m->reg + (addr - m->reg_base);
	return NULL;
}

/* everything that can move from m's transmit ring moves */
static void pump_dir(struct mac *m)
{
	struct sim_lane *sl = m->sl, *pl;
	struct mac *p = m->peer;

	if (!sl || !sl->running || !sl->paths || sl->gone)
		return;
	if (sl->unmarked >= 0) {
		sl->txd[sl->unmarked].word |= RDMANY_TB_D_DONE;
		sl->unmarked = -1;
	}
	pl = p && p->sl && p->sl->running && p->sl->paths && !p->sl->gone && m->cabled &&
	     p->sl->ln->hop_in == sl->ln->hop_out ? p->sl : NULL;
	for (;;) {
		u32 size = sl->size, prod = (sl->tx_word >> 16) % size, w, len;
		struct rdmany_tb_desc *td, *rd;
		uint8_t *src, *dst;

		if (sl->tx_cons == prod)
			break;
		td = &sl->txd[sl->tx_cons];
		w = td->word;
		len = (w & RDMANY_TB_D_LEN_MASK) ? (w & RDMANY_TB_D_LEN_MASK) : RDMANY_TB_FRAME;
		if (!(src = sim_bytes(m, sl, true, td->addr, len))) {
			m->iommu_faults++;
			break;
		}
		if (!pl) {
			if (m->hold)
				break;          /* held: flow control, or a controller that queues */
			td->word = w | RDMANY_TB_D_DONE;
			sl->tx_cons = (sl->tx_cons + 1) % size;
			m->dropped++;
			continue;
		}
		if (pl->rx_prod == (pl->rx_word & 0xFFFF) % pl->size)
			break;                  /* no receive descriptor at the peer: the flow control holds it */
		rd = &pl->rxd[pl->rx_prod];
		if (!(dst = sim_bytes(p, pl, false, rd->addr, len))) {
			p->iommu_faults++;
			break;
		}
		memcpy(dst, src, len);  /* the frame's payload lands where the receive descriptor says */
		rd->word = (w & RDMANY_TB_D_USER_MASK) | RDMANY_TB_D_DONE | (m->crc_next ? RDMANY_TB_D_CRC : 0);
		if (m->crc_next)
			m->crc_next--;
		pl->rx_prod = (pl->rx_prod + 1) % pl->size;
		if (sl->unmarked >= 0)
			sl->txd[sl->unmarked].word |= RDMANY_TB_D_DONE;
		if (m->lead) {
			sl->unmarked = (int)sl->tx_cons;
		} else {
			td->word = w | RDMANY_TB_D_DONE;
			sl->unmarked = -1;
		}
		sl->tx_cons = (sl->tx_cons + 1) % size;
		m->delivered++;
	}
}

/* ---- the environment ------------------------------------------------------------------------- */

void *lcore_env_page_alloc(void) { return calloc(1, 4096); }
void lcore_env_page_free(void *p) { free(p); }
void lcore_env_janitor_arm(struct lcore_pos *pos, unsigned int ms) { mac_of(pos)->armed = ms; }
/* the core asks the front end to take the owner's mappings back: the register pages, or everything */
void lcore_env_lane_zap(struct lcore_lane *ln, bool all)
{
	struct mac *m = mac_of(ln->pos);

	ev_add(all ? EV_ZAP_ALL : EV_ZAP_REGS, m->idx);
	m->regs_mapped = false;
}
void lcore_env_port_event(struct lcore_pos *pos, bool up) { (void)pos; (void)up; port_events++; }
unsigned int lcore_env_lane_id_get(void) { return next_id++; }
void lcore_env_lane_id_put(unsigned int id) { (void)id; }
u64 lcore_env_now_ms(void) { return model_now; }
/* as the shell: the reset's environment, inert (lcore_auto_reset 0) */
void lcore_env_reset_arm(struct lcore_ctl *ctl, unsigned int ms) { (void)ctl; (void)ms; }
unsigned int lcore_env_users(struct lcore_pos *pos) { (void)pos; return 0; }
bool lcore_env_reset_uevent(struct lcore_pos *pos, const char *function, const char *reading, char *dev, size_t len)
{
	(void)pos; (void)function; (void)reading;
	if (dev && len)
		dev[0] = 0;
	return false;
}

/* ---- the shell, as it is to call the core ---------------------------------------------------------- */

static void mac_init(struct mac *m, struct mac *peer, int idx)
{
	memset(m, 0, sizeof(*m));
	m->idx = idx;
	m->peer = peer;
	m->cabled = true;
	m->family_holds = 8;            /* Apple's own driver holds wire hop 8 */
	lcore_pos_init(&m->pos, &mac_ops, m);
	m->pos.present = true;
	m->pos.send_first = true;       /* a Mac may send a lane's first frame */
	m->pos.keep_paths = false;      /* a drained lane does not outlive its owner */
	m->pos.revive = false;          /* the service ends with the link: no lost lane comes back */
	m->pos.drop_pending = false;
	m->pos.max_hop_out = m->pos.max_hop_in = 15;
	memset(m->pos.local_uuid, 0xA0 + idx, 16);
	memset(m->pos.remote_uuid, 0xA0 + (idx ^ 1), 16);
	snprintf(m->pos.where, sizeof(m->pos.where), "mac%d", idx);
	lcore_ctl_init(&m->ctl, idx ? "controller b" : "controller a", false);
	lcore_pos_attach(&m->pos, &m->ctl);
}

static void macs(struct mac *a, struct mac *b)
{
	mac_init(a, b, 0);
	mac_init(b, a, 1);
	nev = 0;
}

/* the ring-mode geometry of interface 4: the extension's fixed buffers */
static struct rdmany_tb_claim mac_rq(u32 ring, u32 hop_out, u32 hop_in)
{
	struct rdmany_tb_claim rq;

	memset(&rq, 0, sizeof(rq));
	rq.ring_size = ring;
	rq.e2e = 3;
	rq.hop_out = hop_out;
	rq.hop_in = hop_in;
	rq.tx_bytes = RTBM_TX_BYTES;
	rq.rx_bytes = RTBM_RX_BYTES;
	rq.chunk_bytes = RTBM_CHUNK_BYTES;
	return rq;
}

/* the shell's postRx: receive slots first .. first + count - 1, 32 a call; `peer`: its frames move after each call
 * (a peer already sending while the claim posts) */
static int post_rx_pumped(struct lcore_lane *ln, u32 first, u32 count, struct mac *peer)
{
	struct rdmany_tb_post_entry e[RDMANY_TB_POST_MAX];
	u32 slot = first, end = first + count, n, i;
	int ret = 0;

	while (!ret && slot < end) {
		n = min(end - slot, RDMANY_TB_POST_MAX);
		for (i = 0; i < n; i++) {
			e[i].slot = slot + i;
			e[i].word = 0;
		}
		ret = lcore_post(ln, RDMANY_TB_RING_RX, n, e);
		slot += n;
		if (peer)
			pump_dir(peer);
	}
	return ret;
}

/* rtbm_hw_rx_fill: the eager claim's receive descriptors, written as the process would write them */
static bool sim_rx_fill(struct lcore_lane *ln, u32 from, u32 n)
{
	struct sim_lane *sl = ln->hw;
	u32 i, d;

	if (!sl || sl->gone || !ln->krx.d || n >= ln->ring_size)
		return false;
	for (i = 0; i < n; i++) {
		d = (from + i) % ln->ring_size;
		sl->rxd[d].addr = sl->rx_base + (u64)d * RDMANY_TB_FRAME;
		sl->rxd[d].time = 0;
		sl->rxd[d].word = RDMANY_TB_D_POSTED;
	}
	return true;
}

/* CLAIM in ring mode, as ringClaimL makes it: the claim; for a fresh lane the rings, a refusal when the kernel's
 * posting would not begin at the ring's software index, the receive descriptors but the last (the kernel's POSTs;
 * with the eager claim, the unlock before the rings, the shell's fill and the index stored through the core),
 * the paths (the core's R4), then the last descriptor (its credit grant on an active path); a failure after the
 * lane was made releases it. The answer's receive indexes in m->ans_rx_tail (the kernel's: the ring's first
 * descriptor, where its posting began; for comparison the kernel's tail before the last post, an answer the shell
 * does not give, in m->ans_prelast_rx_tail) and m->ans_rx_head. `pumped`: a peer whose frames move during the posting
 * and between the paths and the last post */
static int shell_claim_full(struct mac *m, u32 ring, u32 hop_out, u32 hop_in, bool noadopt, bool eager,
			    struct mac *pumped, bool *adopted)
{
	struct rdmany_tb_claim rq = mac_rq(ring, hop_out, hop_in);
	struct rdmany_tb_lane_info i;
	u32 from = 0, to = 0, size = ring, tail = 0, head0 = 0;
	bool ad = false;
	int ret = lcore_claim(&m->pos, &rq, m, noadopt || eager, &m->ln, &ad);

	if (adopted)
		*adopted = ad;
	m->reaped = 0;
	if (ret)
		return ret;
	if (!ad) {
		if (eager)
			ret = lcore_unlock_early(m->ln, RDMANY_TB_UNLOCKED_DESC | RDMANY_TB_UNLOCKED_REGS);
		if (!ret)
			ret = lcore_start(m->ln);
		head0 = m->ln ? m->ln->krx.head : 0;
		if (!ret && !eager && m->ln->rx_sw_start != head0)
			ret = -EIO;     /* the kernel's posting begins at krx.head: refused */
		if (!ret && !eager)
			ret = post_rx_pumped(m->ln, 0, size - 2, pumped);
		if (!ret && eager) {
			from = m->ln->rx_sw_start;
			to = (from + size - 1) % size;
			ret = sim_rx_fill(m->ln, from, size - 2) ?
				lcore_kick(m->ln, RDMANY_TB_RING_RX, (from + size - 2) % size) : -ENETDOWN;
			if (pumped)
				pump_dir(pumped);
		}
		m->pre_paths = pumped ? pumped->delivered : 0;
		if (!ret)
			ret = lcore_paths(m->ln);
		if (!ret && pumped)
			pump_dir(pumped);
		if (!ret && !eager) {
			tail = m->ln->krx.tail;
			m->reaped = (tail + size - head0) % size;
			ret = post_rx_pumped(m->ln, size - 2, 1, NULL);
		}
		if (!ret && eager)
			ret = sim_rx_fill(m->ln, (from + size - 2) % size, 1) ? lcore_kick(m->ln, RDMANY_TB_RING_RX, to) :
										-ENETDOWN;
		if (ret) {
			m->pos.keep_paths = false;
			lcore_release(m->ln);
			m->ln = NULL;
			return ret;
		}
	}
	m->park_lane = 0;       /* ringClaimL: the bound's watch starts again at the lane's next park */
	lcore_info(m->ln, &i);
	m->ans_rx_tail = ad ? i.rx_tail : eager ? from : head0;
	m->ans_prelast_rx_tail = ad ? i.rx_tail : eager ? from : tail;
	m->ans_rx_head = eager && !ad ? to : i.rx_head;
	return 0;
}

/* the shell's ringClaimL: a claim refused for room (-EBUSY: the service holds one ring pair) at a position that keeps
 * no lane takes the sink of the release's grace down first, drained, then claims again: no claim waits for the grace's
 * end, whatever wire hops it asks (remakeParked) */
static int shell_grace_take(struct mac *m)
{
	struct lcore_lane *p = list_empty(&m->pos.lanes) ? NULL : list_entry(m->pos.lanes.next, struct lcore_lane, node);

#ifndef LANECLEAR_BASE
	return !m->pos.keep_paths && p && !p->owner && p->state == RDMANY_TB_ST_PARKED && !lcore_tx_pending(p) &&
	       !lcore_end_sink(&m->pos, p->hop_out, p->hop_in);
#else                   /* `make laneclear-base`: the core before the fix has no sink of a release's grace */
	(void)p;
	return 0;
#endif
}

static int shell_claim2(struct mac *m, u32 ring, u32 hop_out, u32 hop_in, bool fresh, bool *adopted)
{
	int ret = shell_claim_full(m, ring, hop_out, hop_in, fresh, false, NULL, adopted);

	if (ret == -EBUSY && shell_grace_take(m))
		ret = shell_claim_full(m, ring, hop_out, hop_in, fresh, false, NULL, adopted);
	return ret;
}

static int shell_claim(struct mac *m, u32 ring, u32 hop, bool *adopted)
{
	return shell_claim2(m, ring, hop, hop, false, adopted);
}

/* "first free from N" over a core that takes exact hops: the next hop while the claim answers EBUSY */
static int shell_claim_first_free(struct mac *m, u32 start, u32 ring, bool *adopted)
{
	int ret = -EBUSY, again;
	u32 h;

	for (again = 0; again < 2 && ret == -EBUSY; again++) {
		if (again && !shell_grace_take(m))
			break;
		for (h = start; h <= m->pos.max_hop_out && ret == -EBUSY; h++)
			ret = shell_claim_full(m, ring, h, h, false, false, NULL, adopted);
	}
	return ret;
}

/* the owner closes or dies: the shell clears link_alive in its page, removes the register-page maps, then
 * every other map (or releases them, at a death); only then the core */
static void shell_release(struct mac *m)
{
	ev_add(EV_SHELL_UNMAP, m->idx);
	m->regs_mapped = false;
	lcore_release(m->ln);
	m->ln = NULL;
}

/* willTerminate at a lost link, or the sleep notice: the kernel's own register accesses stop first (the
 * back end's flag, set under each lane's bell, in the lock order pos, lane, bell); then the core is told
 * that the peer went, which takes the owner's register-page maps back */
static void shell_link_lost(struct mac *m)
{
	struct lcore_lane *ln;
	unsigned long flags;

	mutex_lock(&m->pos.lock);
	list_for_each_entry(ln, &m->pos.lanes, node) {
		mutex_lock(&ln->lock);
		spin_lock_irqsave(&ln->bell, flags);
		if (ln->hw)
			((struct sim_lane *)ln->hw)->gone = true;
		spin_unlock_irqrestore(&ln->bell, flags);
		mutex_unlock(&ln->lock);
	}
	mutex_unlock(&m->pos.lock);
	lcore_pos_peer(&m->pos, false);
}

/* the service's stop(): nothing of a lane may outlive it */
static void shell_service_stop(struct mac *m)
{
	lcore_pos_detach(&m->pos);
	/* (the shell cancels its janitor's thread call here) */
	lcore_pos_destroy(&m->pos);
}

/* ---- the owner's process, once it drives the rings ---------------------------------------------- */

static void proc_send(struct mac *m, u32 n)
{
	struct sim_lane *sl = m->sl;
	u32 i;

	for (i = 0; i < n; i++) {
		struct rdmany_tb_desc *d = &sl->txd[m->p_txh];

		d->addr = sl->tx_base + (u64)(m->p_txh % RTBM_TX_SLOTS) * RDMANY_TB_FRAME;
		d->time = 0;
		d->word = 64 | (1u << RDMANY_TB_D_SOF_SHIFT) | (2u << RDMANY_TB_D_EOF_SHIFT) | RDMANY_TB_D_POSTED;
		m->p_txh = (m->p_txh + 1) % sl->size;
	}
	if (!m->regs_mapped) {
		m->stray_stores++;      /* on a Mac: a bad-address fault of the process */
		return;
	}
	sl->tx_word = m->p_txh << 16;
}

/* ---- helpers ----------------------------------------------------------------------------------- */

static void spin(struct mac *a, struct mac *b, int rounds)
{
	while (rounds--) {
		pump_dir(a);
		pump_dir(b);
		lcore_pos_janitor(&a->pos);
		lcore_pos_janitor(&b->pos);
	}
}

static void pump(struct mac *a, struct mac *b)
{
	pump_dir(a);
	pump_dir(b);
}

static int send1(struct lcore_lane *ln, u32 slot)
{
	struct rdmany_tb_post_entry e = { .slot = slot,
		.word = 64 | (1u << RDMANY_TB_D_SOF_SHIFT) | (2u << RDMANY_TB_D_EOF_SHIFT) };

	return lcore_post(ln, RDMANY_TB_RING_TX, 1, &e);
}

static u32 state(struct lcore_lane *ln)
{
	struct rdmany_tb_lane_info i;

	lcore_heard(ln);
	lcore_info(ln, &i);
	return i.state;
}

static struct lcore_lane *lane_of(struct mac *m)
{
	return list_empty(&m->pos.lanes) ? NULL : list_entry(m->pos.lanes.next, struct lcore_lane, node);
}

/* A released lane's grace (the core's LCORE_GO_UNKEPT: a Mac position keeps no lane): the time passes and the janitor
 * tears the sink down, drained */
static void grace_end(struct mac *m)
{
	model_now += lcore_keep_one_grace_ms;
	lcore_pos_janitor(&m->pos);
}

/* both claim wire hop 9; a (a Mac may) probes, b hears and answers, a hears */
static void hello2(struct mac *a, struct mac *b)
{
	CHECK(shell_claim(a, 64, 9, NULL) == 0 && shell_claim(b, 64, 9, NULL) == 0, "claims");
	CHECK(send1(a->ln, 0) == 0, "a's probe");
	pump(a, b);
	CHECK(state(b->ln) == RDMANY_TB_ST_HEARD && send1(b->ln, 0) == 0, "b's answer");
	pump(a, b);
	CHECK(state(a->ln) == RDMANY_TB_ST_HEARD, "a has not heard");
}

/* a drives its rings from here on (both levels), as the library does after its unlock */
static void a_unlocks(struct mac *a)
{
	struct rdmany_tb_lane_info i;

	CHECK(lcore_unlock(a->ln, RDMANY_TB_UNLOCKED_DESC) == 0 && lcore_unlock(a->ln, RDMANY_TB_UNLOCKED_REGS) == 0, "unlock");
	lcore_info(a->ln, &i);
	a->p_txh = i.tx_head;
	a->regs_mapped = true;
}

static void no_harm(struct mac *a, struct mac *b, unsigned long forced)
{
	CHECK(a->stops_over_pending + b->stops_over_pending == forced,
	      "rings stopped over frames the controller held: %lu and %lu, expected %lu in all",
	      a->stops_over_pending, b->stops_over_pending, forced);
	CHECK(!a->iommu_faults && !b->iommu_faults, "a descriptor address outside the lane's buffers (a panic on a Mac)");
	CHECK(!a->touched_gone && !b->touched_gone, "a register store after the link went");
	CHECK(!a->stray_stores && !b->stray_stores, "a process store into a removed register page");
	CHECK(!a->stops_unmarked && !b->stops_unmarked, "rings stopped under a descriptor without its done mark");
}

static void fini(struct mac *a, struct mac *b)
{
	shell_service_stop(a);
	shell_service_stop(b);
	CHECK(list_empty(&a->pos.lanes) && list_empty(&b->pos.lanes), "lanes left at the end");
}

/* ---- the scenarios --------------------------------------------------------------------------------- */

/* A claim; the receive descriptors; one probe and not two before anything is heard; heard on a clean
 * frame and not on a damaged one; the unlock levels; a release with nothing pending. */
static void t_claim_quiet_heard(void)
{
	struct mac a, b;
	struct rdmany_tb_post_entry two[2] = { { 1, 64 | (1u << 16) | (2u << 12) }, { 2, 64 | (1u << 16) | (2u << 12) } };
	bool ad = true;
	int s, w, p, i;
	unsigned int e0;

	macs(&a, &b);
	CHECK(shell_claim(&a, 64, 9, &ad) == 0 && !ad, "claim");
	/* the core's order (lcore_start, lcore_post, lcore_paths) is the back end's: the queues start in
	 * rings_start, the router is programmed in paths_on, after the receive descriptors (R4) */
	s = ev_find(EV_START, 0, 0);
	w = ev_find(EV_RX_IDX_WRITE, 0, 0);
	p = ev_find(EV_PATHS_ON, 0, 0);
	CHECK(s >= 0 && w > s && p > w, "order: rings %d, first receive index %d, paths %d", s, w, p);
	CHECK(ev_find(EV_PATHS_ACT, 0, 0) > p && ev_count(EV_PATHS_ACT, 0, 0) == 1 && !a.sl->paths_first_used,
	      "the router programmed at %d, not once after the receive descriptors", ev_find(EV_PATHS_ACT, 0, 0));
	/* the last receive descriptor after the paths: its credit grant leaves on an active path */
	p = ev_find(EV_PATHS_ACT, 0, 0);
	CHECK(ev_count(EV_RX_IDX_WRITE, 0, (unsigned int)p) == 1 && a.ln->krx.head == 63 && a.ans_rx_tail == 0 &&
	      a.ans_rx_head == 63, "receive index stores after the paths: %u; head %u, answered tail %u head %u",
	      ev_count(EV_RX_IDX_WRITE, 0, (unsigned int)p), a.ln->krx.head, a.ans_rx_tail, a.ans_rx_head);
	CHECK(state(a.ln) == RDMANY_TB_ST_QUIET, "not quiet: %u", state(a.ln));
	CHECK(a.ln->ktx.d && a.ln->krx.d, "the descriptor memory set at rings_start was not taken");
	CHECK(lcore_unlock(a.ln, RDMANY_TB_UNLOCKED_DESC) == -ENOTCONN, "unlocked before anything was heard");
	CHECK(send1(a.ln, 0) == 0, "the first frame (a Mac may send first)");
	CHECK(send1(a.ln, 1) == -EAGAIN, "a second frame while quiet");
	CHECK(lcore_post(a.ln, RDMANY_TB_RING_TX, 2, two) == -EAGAIN, "two frames in one post while quiet");
	pump(&a, &b);           /* b holds no path: the Mac's controller lets the frame leave, it is dropped */
	CHECK(a.dropped == 1, "dropped %lu", a.dropped);
	CHECK(send1(a.ln, 1) == 0, "a probe after the first one left");
	CHECK(shell_claim(&b, 64, 9, NULL) == 0, "b claims");
	pump(&a, &b);
	CHECK(state(b.ln) == RDMANY_TB_ST_HEARD, "b has not heard a's probe: %u", state(b.ln));
	CHECK(state(a.ln) == RDMANY_TB_ST_QUIET, "a heard without a frame");
	b.crc_next = 1;
	CHECK(send1(b.ln, 0) == 0, "b's damaged frame");
	pump(&a, &b);
	CHECK(state(a.ln) == RDMANY_TB_ST_QUIET, "a damaged frame was heard");
	CHECK(send1(b.ln, 1) == 0, "b's clean frame");
	pump(&a, &b);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD, "a clean frame was not heard: %u", state(a.ln));
	for (i = 0; i < 20; i++)
		CHECK(send1(a.ln, 2 + i) == 0, "a heard lane refused frame %d", i);
	CHECK(lcore_unlock(a.ln, RDMANY_TB_UNLOCKED_REGS) == -EINVAL, "the register pages before the descriptors");
	CHECK(lcore_unlock(a.ln, RDMANY_TB_UNLOCKED_DESC) == 0, "DESC");
	CHECK(send1(a.ln, 30) == -EPERM, "the kernel wrote a descriptor of a ring the process drives");
	CHECK(lcore_unlock(a.ln, RDMANY_TB_UNLOCKED_REGS) == 0, "REGS");
	CHECK(lcore_unlock(a.ln, RDMANY_TB_UNLOCKED_REGS) == 0, "a level held, asked again");
	CHECK(lcore_kick(a.ln, RDMANY_TB_RING_TX, a.ln->ktx.head) == 0, "BELL");
	pump(&a, &b);
	CHECK(b.delivered + a.delivered == 23, "delivered %lu", a.delivered + b.delivered);
	/* a release with nothing pending: the lane a sink for the grace (rings and paths kept, nothing pending, nobody
	 * owns it), then at the grace's end rings and paths go */
	e0 = nev;
	shell_release(&a);
	CHECK(lane_of(&a) && lane_of(&a)->state == RDMANY_TB_ST_PARKED && !lane_of(&a)->owner &&
	      lcore_tx_pending(lane_of(&a)) == 0 && ev_find(EV_PATHS_OFF, 0, e0) < 0,
	      "a drained lane was not a sink for the grace");
	grace_end(&a);
	CHECK(list_empty(&a.pos.lanes), "the sink was kept past the grace");
	p = ev_find(EV_PATHS_OFF, 0, e0);
	s = ev_find(EV_STOP, 0, e0);
	w = ev_find(EV_FREE, 0, e0);
	CHECK(p >= 0 && s > p && w > s, "the end of a lane: paths_off %d, rings_stop %d, lane_free %d", p, s, w);
	CHECK(ev_count(EV_ZAP_REGS, 0, e0) + ev_count(EV_ZAP_ALL, 0, e0) == 0, "the core took mappings back at a release");
	shell_release(&b);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* The owner dies with frames pending toward a peer whose process has gone: the shell takes the mappings
 * back, then the core parks (reading the index words after the maps went), the sink re-arms, the frames
 * leave when the peer's next process opens, the lane is freed. */
static void t_release_pending(void)
{
	struct mac a, b;
	struct lcore_lane *ln;
	unsigned int e0, i;
	int unmap_at, read_at;
	u64 sunk;

	macs(&a, &b);
	a.hold = true;          /* the question F4 answered "held" */
	hello2(&a, &b);
	a_unlocks(&a);
	shell_release(&b);      /* the peer's process ends first: nothing pending there, its lane goes at the grace's end */
	grace_end(&b);
	CHECK(list_empty(&b.pos.lanes), "b's drained lane stayed");
	proc_send(&a, 5);
	pump(&a, &b);
	CHECK(lcore_tx_pending(a.ln) == 5, "pending %u", lcore_tx_pending(a.ln));
	e0 = nev;
	shell_release(&a);      /* a's process is killed */
	/* CORE: lcore_release() takes no mapping back itself; on Linux the front end (ibdev.c) does it before.
	 * The Mac shell must remove the register-page maps, then the rest, before it calls lcore_release(). */
	CHECK(ev_count(EV_ZAP_REGS, 0, e0) + ev_count(EV_ZAP_ALL, 0, e0) == 0, "the core took mappings back itself");
	unmap_at = ev_find(EV_SHELL_UNMAP, 0, e0);
	read_at = ev_find(EV_IDX_READ, 0, e0);
	CHECK(unmap_at >= 0 && read_at > unmap_at, "the park read the index words (%d) before the maps went (%d)",
	      read_at, unmap_at);
	ln = lane_of(&a);
	CHECK(ln && ln->state == RDMANY_TB_ST_PARKED && !ln->owner && !ln->unlock && lcore_tx_pending(ln) == 5,
	      "not parked with its 5 frames");
	CHECK(ln && ln->ktx.head == a.p_txh, "the kernel did not take the transmit ring back where the process left it");
	CHECK(a.armed == LCORE_JANITOR_FAST_MS, "the janitor was armed at %u", a.armed);
	/* the peer's next process, on hops that do not take a's frames (b's receive hop is 11): b's frames reach
	 * a's parked lane and are sunk; a's stay pending */
	CHECK(shell_claim2(&b, 64, 9, 11, false, NULL) == 0, "b's next process");
	sunk = ln ? ln->status->sunk : 0;
	CHECK(send1(b.ln, 0) == 0, "b's probe toward the parked lane");
	for (i = 0; i < 3; i++) {
		pump(&a, &b);
		/* CORE: while frames are pending the janitor stays at 50 ms for ever (pending keeps it fast); the
		 * design's "then 1 s" is the kernel-mediated rule's (kmed.c) */
		CHECK(lcore_pos_janitor(&a.pos) == LCORE_JANITOR_FAST_MS, "janitor pace");
		lcore_pos_janitor(&b.pos);
	}
	CHECK(ln && ln->status->sunk > sunk && lcore_tx_pending(ln) == 5, "the sink did not give back b's frame (%llu)",
	      ln ? (unsigned long long)(ln->status->sunk - sunk) : 0ull);
	no_harm(&a, &b, 0);
	/* b's process ends and its next takes a's frames: a's lane drains and is freed */
	shell_release(&b);
	grace_end(&b);          /* b's next process asks other hops than its sink's: after the grace */
	CHECK(shell_claim(&b, 64, 9, NULL) == 0, "b's process on the same hops");
	spin(&a, &b, 3);
	CHECK(list_empty(&a.pos.lanes), "a's drained lane was not freed");
	CHECK(b.ln && a.delivered >= 5, "a's frames did not reach b: %lu", a.delivered);
	shell_release(&b);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* A parked lane is adopted by a claim of the same geometry once its previous owner's frames have left (until
 * then -EAGAIN, which the shell answers Busy and the library repeats); another geometry, or a claim that never
 * adopts, is refused while frames are pending. */
static void t_adopt(void)
{
	struct mac a, b;
	struct rdmany_tb_lane_info i;
	struct lcore_lane *parked;
	bool ad = false;

	macs(&a, &b);
	a.hold = true;
	hello2(&a, &b);
	a_unlocks(&a);
	shell_release(&b);
	grace_end(&b);          /* b's lane gone: a's frames stay pending (a sink would take them) */
	proc_send(&a, 5);
	pump(&a, &b);
	shell_release(&a);
	parked = lane_of(&a);
	CHECK(parked && parked->state == RDMANY_TB_ST_PARKED, "not parked");
	CHECK(shell_claim(&a, 128, 9, &ad) == -EBUSY, "another ring size");
	CHECK(shell_claim2(&a, 64, 9, 11, false, &ad) == -EBUSY, "another receive hop");
	CHECK(shell_claim2(&a, 64, 9, 9, true, &ad) == -EBUSY, "a claim that never adopts, over pending frames");
	CHECK(shell_claim(&a, 64, 9, &ad) == -EAGAIN && !a.ln && lane_of(&a) == parked && !parked->owner,
	      "the same geometry adopted over the previous owner's five frames");
	CHECK(shell_claim_first_free(&a, 9, 64, &ad) == -EAGAIN, "first free from 9: the shell's loop goes on only on EBUSY");
	/* the peer's next process takes the old frames; the claim that comes next adopts */
	CHECK(shell_claim(&b, 64, 9, NULL) == 0, "b's next process");
	pump(&a, &b);
	CHECK(lane_of(&a) == parked && lcore_tx_pending(parked) == 0 && a.delivered >= 5, "the old frames did not leave");
	CHECK(shell_claim(&a, 64, 9, &ad) == 0 && ad && a.ln == parked, "the same geometry did not adopt");
	lcore_info(a.ln, &i);
	CHECK(i.state == RDMANY_TB_ST_QUIET && i.tx_pending == 0 && !i.unlock, "adopted: state %u pending %u", i.state,
	      i.tx_pending);
	CHECK(lcore_unlock(a.ln, RDMANY_TB_UNLOCKED_DESC) == -ENOTCONN, "an adopted lane unlocked before a frame came in");
	CHECK(state(a.ln) == RDMANY_TB_ST_QUIET, "the old frames' arrival at b made a heard");
	CHECK(send1(b.ln, 0) == 0, "b speaks");
	pump(&a, &b);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD && send1(a.ln, 0) == 0, "the adopter heard and answers");
	pump(&a, &b);
	shell_release(&a);
	shell_release(&b);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* Ring mode's release grace (the link core's LCORE_GO_UNKEPT, keep_one_grace_ms: the shell's lcore_keep_one_grace_ms,
 * RTBM_RELEASE_GRACE_MS as kernel-mediated mode's): an owner that leaves with nothing pending, at a position that keeps
 * no lane (a Mac's, without RTBM_CLAIM_KEEP), leaves its lane a sink: what the peer still sends is given back unread,
 * nothing is pending, nobody owns it. A claim during the grace gets a fresh lane, the sink taken down drained first
 * (never adopted: the fresh owner's indexes start at the ring's start): one of the same geometry through the core, one
 * of other wire hops through the shell (the service holds one ring pair: refused for room, the shell takes the sink
 * down and claims again, as kernel-mediated mode does for any geometry); the shell's first-free walk meets the sink's
 * hops and gets the fresh lane there; at the grace's end the janitor tears the sink down, paths before rings. */
static void t_release_grace_ring(void)
{
	struct mac a, b;
	struct lcore_lane *sink;
	struct rdmany_tb_lane_info i;
	unsigned int e0;
	int p, s, f, w0;
	u64 sunk;
	bool ad = true;

	macs(&a, &b);
	hello2(&a, &b);
	shell_release(&a);
	sink = lane_of(&a);
	CHECK(sink && sink->state == RDMANY_TB_ST_PARKED && !sink->owner && lcore_tx_pending(sink) == 0,
	      "a drained release at a position that keeps no lane: not a sink");
	sunk = sink ? sink->status->sunk : 0;
	CHECK(send1(b.ln, 1) == 0, "the peer's frame after the owner's death");
	pump(&a, &b);
	lcore_pos_janitor(&a.pos);
	CHECK(lane_of(&a) == sink && sink->status->sunk > sunk && lcore_tx_pending(b.ln) == 0,
	      "the sink did not take the peer's frame: sunk %llu, the peer's pending %u",
	      lane_of(&a) == sink ? (unsigned long long)(sink->status->sunk - sunk) : 0ull, lcore_tx_pending(b.ln));
	/* other wire hops during the grace: the shell ends the sink (lcore_end_sink: drained, the core's own line, the
	 * release's reason), then claims: a fresh lane */
	e0 = nev;
	kshim_watch = "the release's sink ended at a new claim during the grace";
	kshim_watched = 0;
	w0 = kshim_warns;
	CHECK(shell_claim2(&a, 64, 10, 10, false, &ad) == 0 && !ad && a.ln && a.ln->hop_out == 10,
	      "other wire hops during the grace: refused");
	CHECK(kshim_watched == 1 && kshim_warns == w0, "the sink's end said %u times, %d warnings", kshim_watched,
	      kshim_warns - w0);
	kshim_watch = NULL;
	s = ev_find(EV_STOP, 0, e0);
	f = ev_find(EV_FREE, 0, e0);
	CHECK(s >= 0 && f > s && ev_find(EV_START, 0, f) > f, "the sink was not taken down before the lane on other hops");
	shell_release(&a);
	sink = lane_of(&a);
	CHECK(sink && sink->hop_out == 10 && sink->state == RDMANY_TB_ST_PARKED, "the lane on hop 10: not a sink");
	/* the same geometry: a fresh lane, the sink taken down drained first */
	e0 = nev;
	CHECK(shell_claim(&a, 64, 10, &ad) == 0 && !ad && a.ln, "a claim during the grace: refused, or adopted");
	s = ev_find(EV_STOP, 0, e0);
	f = ev_find(EV_FREE, 0, e0);
	CHECK(s >= 0 && f > s && ev_find(EV_START, 0, f) > f, "the sink was not taken down before the fresh lane");
	lcore_info(a.ln, &i);
	CHECK(i.state == RDMANY_TB_ST_QUIET && i.tx_pending == 0 && a.ln->status->sunk == 0, "the fresh lane: state %u",
	      i.state);
	no_harm(&a, &b, 0);
	/* the fresh owner's release: a sink again, then the grace's end */
	shell_release(&a);
	CHECK(lane_of(&a) && lane_of(&a)->state == RDMANY_TB_ST_PARKED, "the next release: not a sink");
	model_now += lcore_keep_one_grace_ms - 1;
	lcore_pos_janitor(&a.pos);
	CHECK(lane_of(&a) != NULL, "the sink went before the grace's end");
	e0 = nev;
	model_now += 1;
	lcore_pos_janitor(&a.pos);
	p = ev_find(EV_PATHS_OFF, 0, e0);
	s = ev_find(EV_STOP, 0, e0);
	f = ev_find(EV_FREE, 0, e0);
	CHECK(list_empty(&a.pos.lanes) && p >= 0 && s > p && f > s, "the grace's end: lanes %d, paths_off %d, rings_stop %d, "
	      "lane_free %d", !list_empty(&a.pos.lanes), p, s, f);
	/* the shell's first-free walk from 8 (the family holds 8) meets a sink on 9: a fresh lane there */
	CHECK(shell_claim_first_free(&a, 8, 64, &ad) == 0 && a.ln->hop_out == 9, "first free from 8");
	shell_release(&a);
	CHECK(lane_of(&a) && lane_of(&a)->hop_out == 9 && lane_of(&a)->state == RDMANY_TB_ST_PARKED, "a sink on 9");
	CHECK(shell_claim_first_free(&a, 8, 64, &ad) == 0 && !ad && a.ln && a.ln->hop_out == 9,
	      "first free from 8 during the grace: no fresh lane on 9");
	shell_release(&a);
	grace_end(&a);
	shell_release(&b);
	grace_end(&b);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* The Mac's link loss: the service ends, so everything is released whatever is pending. The calls: the
 * back end's flag (no register access, nothing pending reported), lcore_pos_peer(pos, false) (link_alive 0,
 * reason PEER, the owner's register-page maps taken back, no suspicion), then the owner's release lets
 * the lane go at once; at the service's stop() lcore_pos_destroy() ends a lane whose owner has not closed. */
static void t_link_loss(void)
{
	struct mac a, b;
	unsigned int e0, e1, e2;
	int s, f, warns;

	macs(&a, &b);
	hello2(&a, &b);
	CHECK(send1(a.ln, 1) == 0 && send1(a.ln, 2) == 0 && send1(a.ln, 3) == 0, "frames");
	CHECK(lcore_tx_pending(a.ln) == 3, "pending %u", lcore_tx_pending(a.ln));
	a.cabled = b.cabled = false;
	e0 = nev;
	warns = kshim_warns;
	shell_link_lost(&a);
	shell_link_lost(&b);
	CHECK(a.ln->lost && !a.ln->status->link_alive && a.ln->status->reason == RDMANY_TB_END_PEER,
	      "the lane was not told the link went");
	CHECK(ev_count(EV_ZAP_REGS, 0, e0) == 1 && ev_count(EV_ZAP_ALL, 0, e0) == 0, "not the register pages alone");
	CHECK(a.reads_gone > 0 && a.touched_gone == 0, "the core read the index words after the link went (%lu loads, "
	      "answered by the back end without a register access)", a.reads_gone);
	CHECK(lcore_tx_pending(a.ln) == 0 && !a.ctl.suspect, "pending reported, or the controller made suspect");
	CHECK(send1(a.ln, 4) == -ESHUTDOWN && lcore_unlock(a.ln, RDMANY_TB_UNLOCKED_DESC) == -ESHUTDOWN &&
	      lcore_kick(a.ln, RDMANY_TB_RING_RX, 0) == -ESHUTDOWN, "calls on a lane whose link went");
	/* a's owner closes before the service stops: the lane goes at once */
	e1 = nev;
	shell_release(&a);
	CHECK(list_empty(&a.pos.lanes), "the lost lane was not let go at once");
	s = ev_find(EV_STOP, 0, e1);
	f = ev_find(EV_FREE, 0, e1);
	CHECK(s >= 0 && f > s && ev_find(EV_PATHS_OFF, 0, e1) < 0, "the end of a lost lane: stop %d, free %d, paths_off %d",
	      s, f, ev_find(EV_PATHS_OFF, 0, e1));
	CHECK(a.stops_over_pending == 1, "the frames die with the link: the one stop over pending frames a Mac allows");
	CHECK(kshim_warns == warns, "the core warned at a loss with nothing pending reported");
	shell_service_stop(&a);
	{
		struct rdmany_tb_claim rq = mac_rq(64, 9, 9);
		struct lcore_lane *ln;
		bool ad;

		CHECK(lcore_claim(&a.pos, &rq, &a, false, &ln, &ad) == -ENETDOWN, "a claim on a service that stopped");
	}
	/* b's owner has not closed when its service stops: lcore_pos_destroy() takes everything */
	e2 = nev;
	shell_service_stop(&b);
	CHECK(ev_count(EV_ZAP_ALL, 1, e2) == 1 && ev_find(EV_STOP, 1, e2) >= 0, "the lane was not ended at the stop");
	/* CORE: lcore_pos_destroy() writes state DESTROYED and reason HOST over the PEER that lcore_pos_peer() wrote;
	 * the Mac shell's status page keeps LOST and PEER (it mirrors the core's page before the stop) */
	CHECK(b.ln->state == RDMANY_TB_ST_DESTROYED && b.ln->status->reason == RDMANY_TB_END_HOST,
	      "state %u reason %u", b.ln->state, b.ln->status->reason);
	CHECK(!list_empty(&b.pos.lanes), "the owner's lane was freed under it");
	shell_release(&b);
	CHECK(list_empty(&b.pos.lanes), "the owner's lane stayed after its release");
	no_harm(&a, &b, 1);
	fini(&a, &b);
}

/* A parked lane (nobody owns it) when the link goes: freed at the janitor's next pass. */
static void t_link_loss_parked(void)
{
	struct mac a, b;

	macs(&a, &b);
	a.hold = true;
	hello2(&a, &b);
	shell_release(&b);
	grace_end(&b);          /* b's lane gone: a's frames stay pending (b's sink would take them) */
	CHECK(send1(a.ln, 1) == 0 && send1(a.ln, 2) == 0, "frames");
	pump(&a, &b);
	shell_release(&a);
	CHECK(lane_of(&a) && lane_of(&a)->state == RDMANY_TB_ST_PARKED, "not parked");
	a.cabled = false;
	shell_link_lost(&a);
	CHECK(a.armed == LCORE_JANITOR_FAST_MS, "the janitor was not armed: %u", a.armed);
	lcore_pos_janitor(&a.pos);
	CHECK(list_empty(&a.pos.lanes), "a parked lane outlived its link");
	CHECK(a.touched_gone == 0, "a register store after the link went");
	no_harm(&a, &b, 1);
	fini(&a, &b);
}

/* What the core does when only the peer is reported gone, by a back end whose registers stay powered (a
 * Linux host interface): not the Mac's case, shown for the difference. */
static void t_peer_only_gone(void)
{
	struct mac a, b;
	struct lcore_lane *ln;
	bool ad;
	int n;

	macs(&a, &b);
	hello2(&a, &b);
	CHECK(send1(a.ln, 1) == 0 && send1(a.ln, 2) == 0 && send1(a.ln, 3) == 0, "frames");
	a.cabled = b.cabled = false;
	lcore_pos_peer(&a.pos, false);    /* no "link gone" flag: the index words are still read */
	CHECK(a.ln->lost && !a.ln->status->link_alive && state(a.ln) == RDMANY_TB_ST_HEARD,
	      "lost, link_alive 0, the state kept");
	CHECK(ev_count(EV_ZAP_REGS, 0, 0) == 1 && ev_count(EV_ZAP_ALL, 0, 0) == 0, "the register pages alone");
	CHECK(a.ctl.suspect, "the controller is not suspect after its paths went over pending frames");
	CHECK(send1(a.ln, 4) == -ESHUTDOWN, "a frame toward a host that is gone");
	shell_release(&a);
	ln = lane_of(&a);
	CHECK(ln && ln->lost && ln->state == RDMANY_TB_ST_PARKED && lcore_tx_pending(ln) == 3, "not parked lost");
	if (ln) {
		u64 sunk = ln->status->sunk;

		CHECK(lcore_pos_janitor(&a.pos) == LCORE_JANITOR_SLOW_MS && ln->status->sunk == sunk,
		      "a lost lane: looked at every second, never sunk");
	}
	/* the same peer back: with the Mac's policy (no revive) the lane is not adopted */
	a.cabled = b.cabled = true;
	lcore_pos_peer(&a.pos, true);
	CHECK(shell_claim(&a, 64, 9, &ad) == -EBUSY, "a lost lane was adopted");
	/* CORE: with revive and no peer_back operation a lost lane never gets its paths back */
	a.pos.revive = true;
	for (n = 0; n < 3; n++)
		lcore_pos_janitor(&a.pos);
	CHECK(lane_of(&a) == ln && ln->lost && shell_claim(&a, 64, 9, &ad) == -EBUSY, "revived without peer_back");
	/* the administrator's word */
	CHECK(lcore_teardown_parked(&a.pos, 9, 9) == 0 && list_empty(&a.pos.lanes), "forced teardown");
	shell_release(&b);
	no_harm(&a, &b, 1);
	fini(&a, &b);
	/* where the policy lets the controller be deactivated over pending frames, after lcore_lost_teardown_ms */
	macs(&a, &b);
	hello2(&a, &b);
	CHECK(send1(a.ln, 1) == 0 && send1(a.ln, 2) == 0, "frames");
	a.pos.drop_pending = true;
	lcore_lost_teardown_ms = 30000;
	a.cabled = b.cabled = false;
	lcore_pos_peer(&a.pos, false);
	shell_release(&a);
	shell_release(&b);
	CHECK(lane_of(&a) != NULL, "a lost lane with frames pending went at once");
	model_now += 30001;
	lcore_pos_janitor(&a.pos);
	CHECK(list_empty(&a.pos.lanes) && a.pos.lost_dropped == 2, "not torn down after the delay (dropped %llu)",
	      (unsigned long long)a.pos.lost_dropped);
	lcore_lost_teardown_ms = 0;
	no_harm(&a, &b, 1);
	fini(&a, &b);
}

/* The eager claim (RTBM_CLAIM_EAGER), over the core: a claim that never adopts, the unlock before
 * the rings start (lcore_unlock_early), and at close the release then the administrator's teardown. Under the
 * core's R4 the paths wait for the receive ring's index to move: the process could post nothing before the
 * claim returns, so the shell writes the descriptors as it would (rtbm_hw_rx_fill) and stores the index
 * through the core (lcore_kick), and the claim's answer gives those indexes (the library takes them as they are,
 * tbk4_ring_old). */
static void t_eager_claim(void)
{
	struct mac a, b;
	struct rdmany_tb_claim rq = mac_rq(64, 9, 9);
	struct lcore_lane *ln;
	struct sim_lane *sl;
	unsigned int e0;
	int w, p, i, done;
	bool ad;

	/* the core's rule, alone: no path while the index the process writes has not moved */
	macs(&a, &b);
	CHECK(lcore_claim(&a.pos, &rq, &a, true, &ln, &ad) == 0 && !ad, "claim");
	CHECK(lcore_unlock_early(ln, RDMANY_TB_UNLOCKED_DESC | RDMANY_TB_UNLOCKED_REGS) == 0, "unlock before the rings");
	CHECK(lcore_start(ln) == 0, "start");
	e0 = nev;
	CHECK(lcore_paths(ln) == -EAGAIN && ev_find(EV_PATHS_ON, 0, e0) < 0 && ln->state == RDMANY_TB_ST_RINGS,
	      "paths over a receive ring with no descriptor (R4): %d", ln->state);
	lcore_release(ln);
	CHECK(list_empty(&a.pos.lanes), "the lane refused its paths was not let go");
	fini(&a, &b);

	/* the shell's eager claim */
	macs(&a, &b);
	a.hold = true;
	CHECK(shell_claim(&b, 64, 9, NULL) == 0, "b");
	CHECK(send1(b.ln, 0) == 0, "b probes before a's claim");
	pump(&a, &b);           /* a holds no path: the frame leaves b and is dropped */
	CHECK(shell_claim_full(&a, 64, 9, 9, false, true, &b, &ad) == 0 && !ad, "the shell's eager claim");
	a.regs_mapped = true;
	sl = a.sl;
	w = ev_find(EV_RX_IDX_WRITE, 0, 0);
	p = ev_find(EV_PATHS_ACT, 0, 0);
	CHECK(w >= 0 && p > w && a.ans_rx_tail == a.ln->rx_sw_start && a.ans_rx_head == (a.ln->rx_sw_start + 63) % 64,
	      "receive index %d before the paths %d; answered tail %u head %u", w, p, a.ans_rx_tail, a.ans_rx_head);
	CHECK(ev_count(EV_RX_IDX_WRITE, 0, (unsigned int)p) == 1 && (sl->rx_word & 0xFFFF) == a.ans_rx_head,
	      "the last descriptor's index after the paths: %u stores, index %u", ev_count(EV_RX_IDX_WRITE, 0, (unsigned int)p),
	      sl->rx_word & 0xFFFF);
	CHECK(state(a.ln) == RDMANY_TB_ST_QUIET && (a.ln->unlock & RDMANY_TB_UNLOCKED_REGS), "quiet, both levels held");
	for (i = 0, done = 0; i < 63; i++) {
		u32 d = (a.ans_rx_tail + (u32)i) % 64;

		CHECK(sl->rxd[d].addr == sl->rx_base + (u64)d * RDMANY_TB_FRAME, "descriptor %u not at slot %u", d, d);
		done += (sl->rxd[d].word & RDMANY_TB_D_DONE) != 0;
	}
	CHECK(done == 0, "%d descriptors filled at the claim", done);
	/* the peer's next frame lands in the first descriptor the answer gave */
	CHECK(send1(b.ln, 1) == 0, "b's frame");
	pump(&a, &b);
	CHECK(sl->rxd[a.ans_rx_tail].word & RDMANY_TB_D_DONE, "b's frame is not at the answer's tail");
	CHECK(send1(a.ln, 0) == -EPERM, "the kernel posted on a ring the process drives");
	shell_release(&b);      /* b's process goes, its lane at the grace's end: a's next frames are held */
	grace_end(&b);
	proc_send(&a, 2);       /* two frames before anything is heard: the eager claim does not keep R1 */
	pump(&a, &b);
	CHECK(lcore_tx_pending(a.ln) == 2, "pending %u", lcore_tx_pending(a.ln));
	shell_release(&a);
	CHECK(lane_of(&a) && lane_of(&a)->state == RDMANY_TB_ST_PARKED, "parked first");
	CHECK(lcore_teardown_parked(&a.pos, 9, 9) == 0 && list_empty(&a.pos.lanes),
	      "torn down at close, as the eager claim asks");
	no_harm(&a, &b, 1);
	fini(&a, &b);
}

/* Wire hops: the core takes exact hops only. */
static void t_hops(void)
{
	struct mac a, b;
	struct rdmany_tb_claim rq;
	struct lcore_lane *ln;
	bool ad = false;

	macs(&a, &b);
	/* CORE: hop 0 is the Linux default, 10, not "the first free hop"; and the claim takes no flag */
	rq = mac_rq(64, 0, 0);
	CHECK(lcore_claim(&a.pos, &rq, &a, false, &ln, &ad) == 0 && ln->hop_out == RDMANY_TB_DEFAULT_HOP &&
	      ln->hop_in == RDMANY_TB_DEFAULT_HOP, "hop 0");
	lcore_release(ln);
	rq = mac_rq(64, 9, 9);
	rq.flags = 1;
	CHECK(lcore_claim(&a.pos, &rq, &a, false, &ln, &ad) == -EINVAL, "a flag");
	/* the Mac's receive buffer (512 slots) bounds the ring through the core's own check */
	rq = mac_rq(1024, 9, 9);
	CHECK(lcore_claim(&a.pos, &rq, &a, false, &ln, &ad) == -EINVAL, "ring of 1024 with 512 receive slots");
	/* "first free from 8" in the shell: the family holds 8, the claim of 9 succeeds */
	CHECK(shell_claim_first_free(&a, 8, 64, &ad) == 0 && a.ln->hop_out == 9 && !ad, "first free from 8");
	CHECK(shell_claim(&b, 64, 9, NULL) == 0, "b");
	CHECK(send1(a.ln, 0) == 0, "probe");
	pump(&a, &b);
	CHECK(send1(b.ln, 0) == 0, "answer");
	pump(&a, &b);
	shell_release(&b);      /* b leaves, its lane at the grace's end: a's next frames are held */
	grace_end(&b);
	CHECK(list_empty(&b.pos.lanes), "b's drained lane stayed");
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD && send1(a.ln, 1) == 0, "a frame");
	a.hold = true;
	pump(&a, &b);
	shell_release(&a);
	CHECK(lane_of(&a) && lane_of(&a)->hop_out == 9, "not parked on hop 9");
	/* the same search meets the lane parked on 9 over its frame: -EAGAIN stops it there, and it adopts the
	 * lane once the frame has left */
	CHECK(shell_claim_first_free(&a, 8, 64, &ad) == -EAGAIN && !a.ln, "first free from 8 went past the lane on 9");
	CHECK(shell_claim(&b, 64, 9, NULL) == 0, "b again");
	pump(&a, &b);
	CHECK(shell_claim_first_free(&a, 8, 64, &ad) == 0 && ad && a.ln->hop_out == 9,
	      "first free from 8 did not adopt the lane on 9");
	spin(&a, &b, 2);
	shell_release(&a);
	shell_release(&b);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* The controller's index may lead the done marks (seen on the bench): the back end's rule keeps the core
 * from counting "nothing pending" while a descriptor lacks its mark. */
static void t_index_lag(void)
{
	struct mac a, b;

	macs(&a, &b);
	hello2(&a, &b);
	a.lead = true;
	CHECK(send1(a.ln, 1) == 0, "frame");
	pump_dir(&a);
	CHECK(a.sl->unmarked >= 0 && a.sl->tx_cons == (a.sl->tx_word >> 16) % a.sl->size, "the model did not lead");
	CHECK(lcore_tx_pending(a.ln) == 1, "nothing pending counted while a descriptor lacked its mark");
	shell_release(&a);
	CHECK(lane_of(&a) && lane_of(&a)->state == RDMANY_TB_ST_PARKED, "torn down under a descriptor without its mark");
	spin(&a, &b, 2);        /* the mark comes; the janitor then lets the lane go */
	CHECK(list_empty(&a.pos.lanes), "the lane stayed after the mark came");
	shell_release(&b);
	no_harm(&a, &b, 0);
	fini(&a, &b);
	/* the index alone would have let the core stop the rings under it */
	macs(&a, &b);
	hello2(&a, &b);
	a.lead = true;
	a.naive_idx = true;
	CHECK(send1(a.ln, 1) == 0, "frame");
	pump_dir(&a);
	CHECK(lcore_tx_pending(a.ln) == 0, "the index alone counts nothing pending");
	shell_release(&a);
	grace_end(&a);          /* the sink's end: drained by the index alone */
	CHECK(list_empty(&a.pos.lanes) && a.stops_unmarked == 1, "the rings were not stopped under the unmarked descriptor");
	a.stops_unmarked = 0;
	shell_release(&b);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* RTBM_CLAIM_REMAKE as the shell makes it: the core's "never adopt" (a drained lane nobody owns on the wire
 * hops asked is taken down first); when the claim still meets a parked lane on other wire hops (the ring pair
 * is held), the shell takes a drained one down itself (lcore_teardown_parked) and claims again. */
static int shell_remake(struct mac *m, u32 ring, u32 hop, bool *adopted)
{
	int ret = shell_claim2(m, ring, hop, hop, true, adopted);
	struct lcore_lane *p = lane_of(m);

	if (ret == -EBUSY && p && !p->owner && p->state == RDMANY_TB_ST_PARKED && !lcore_tx_pending(p) &&
	    !lcore_teardown_parked(&m->pos, p->hop_out, p->hop_in))
		ret = shell_claim2(m, ring, hop, hop, true, adopted);
	return ret;
}

/* A lane kept between processes (RTBM_CLAIM_KEEP: the shell sets the position's keep_paths after the claim),
 * what another geometry gets, and the two ways to a fresh end: a claim with RTBM_CLAIM_REMAKE, or the owner
 * dropping the policy (the KEEP call) before it closes. */
static void t_keep(void)
{
	struct mac a, b;
	struct lcore_lane *kept;
	unsigned int e0;
	bool ad = false;
	u64 sunk;
	int s0, f0;

	macs(&a, &b);
	hello2(&a, &b);
	a.pos.keep_paths = true;
	e0 = nev;
	shell_release(&a);              /* nothing pending */
	kept = lane_of(&a);
	CHECK(kept && kept->state == RDMANY_TB_ST_PARKED && kept->paths_on && kept->rings_on && !kept->owner &&
	      lcore_tx_pending(kept) == 0, "a kept lane released with nothing pending is not parked with its paths");
	CHECK(ev_find(EV_STOP, 0, e0) < 0 && ev_find(EV_PATHS_OFF, 0, e0) < 0 && ev_find(EV_FREE, 0, e0) < 0,
	      "rings or paths stopped at the release of a kept lane");
	/* the janitor keeps it and sinks what arrives */
	sunk = kept ? kept->status->sunk : 0;
	CHECK(send1(b.ln, 0) == 0, "b sends toward the kept lane");
	spin(&a, &b, 3);
	CHECK(lane_of(&a) == kept && kept->state == RDMANY_TB_ST_PARKED && kept->status->sunk > sunk,
	      "the kept lane was let go or not sunk");
	CHECK(lcore_pos_janitor(&a.pos) != 0, "the janitor stopped looking at the kept lane: its sink would stop");
	/* another geometry: busy (the core never tears a kept lane down for it), the lane stays */
	CHECK(shell_claim(&a, 128, 9, &ad) == -EBUSY && lane_of(&a) == kept, "another ring size on a kept lane");
	CHECK(shell_claim2(&a, 64, 10, 10, false, &ad) == -EBUSY && lane_of(&a) == kept,
	      "other wire hops while the kept lane holds the ring pair");
	/* the same geometry adopts it */
	CHECK(shell_claim(&a, 64, 9, &ad) == 0 && ad && a.ln == kept && state(a.ln) == RDMANY_TB_ST_QUIET,
	      "the same geometry did not adopt the kept lane");
	shell_release(&a);
	CHECK(lane_of(&a) == kept && kept->state == RDMANY_TB_ST_PARKED, "kept again at the adopter's release");

	/* a fresh end by another process, on the kept lane's wire hops: the core takes the drained lane down */
	e0 = nev;
	CHECK(shell_claim2(&a, 64, 9, 9, true, &ad) == 0 && !ad, "remake on the kept lane's wire hops");
	a.pos.keep_paths = false;       /* the remake did not ask to keep */
	s0 = ev_find(EV_STOP, 0, e0);
	f0 = ev_find(EV_FREE, 0, e0);
	CHECK(s0 >= 0 && f0 > s0 && ev_find(EV_START, 0, f0) > f0, "the kept lane was not taken down before the fresh one");
	CHECK(state(a.ln) == RDMANY_TB_ST_QUIET, "the fresh end is not quiet");
	/* a fresh end on other wire hops: the shell takes the drained kept lane down, then claims */
	a.pos.keep_paths = true;
	shell_release(&a);
	CHECK(lane_of(&a) && lane_of(&a)->state == RDMANY_TB_ST_PARKED, "kept before the remake on other hops");
	e0 = nev;
	CHECK(shell_remake(&a, 64, 10, &ad) == 0 && !ad && a.ln->hop_out == 10, "remake on other wire hops");
	a.pos.keep_paths = false;
	CHECK(ev_find(EV_STOP, 0, e0) >= 0, "the kept lane on hop 9 was not taken down");
	shell_release(&a);
	grace_end(&a);
	CHECK(list_empty(&a.pos.lanes), "a lane that was not kept stayed past the grace");

	/* the owner drops the policy before its close: the lane goes at the release */
	CHECK(shell_claim(&a, 64, 9, &ad) == 0 && !ad, "claim");
	a.pos.keep_paths = true;        /* RTBM_CLAIM_KEEP */
	a.pos.keep_paths = false;       /* the KEEP call with 0 */
	shell_release(&a);
	grace_end(&a);
	CHECK(list_empty(&a.pos.lanes), "the owner dropped the keep policy, the lane stayed past the grace");

	/* a remake over pending frames is refused: only the administrator takes that lane down */
	CHECK(shell_claim(&a, 64, 9, &ad) == 0, "claim again");
	CHECK(send1(b.ln, 1) == 0, "b's frame");
	pump(&a, &b);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD, "a has not heard");
	a.pos.keep_paths = true;
	shell_release(&b);              /* the peer's process goes, its lane at the grace's end: a's frames stay */
	grace_end(&b);
	a.hold = true;
	CHECK(send1(a.ln, 2) == 0, "a frame toward a peer with no path");
	pump(&a, &b);
	shell_release(&a);
	CHECK(lane_of(&a) && lcore_tx_pending(lane_of(&a)) == 1, "parked with a frame pending");
	CHECK(shell_remake(&a, 64, 9, &ad) == -EBUSY && lane_of(&a)->state == RDMANY_TB_ST_PARKED,
	      "a remake over a pending frame");
	CHECK(lcore_teardown_parked(&a.pos, 9, 9) == 0 && list_empty(&a.pos.lanes), "the administrator's teardown");
	a.hold = false;

	/* a kept lane goes at a lost link */
	CHECK(shell_claim(&b, 64, 9, NULL) == 0 && shell_claim(&a, 64, 9, &ad) == 0, "claims");
	a.pos.keep_paths = true;
	shell_release(&a);
	CHECK(lane_of(&a) && lane_of(&a)->state == RDMANY_TB_ST_PARKED, "kept before the loss");
	a.cabled = b.cabled = false;
	shell_link_lost(&a);
	lcore_pos_janitor(&a.pos);
	CHECK(list_empty(&a.pos.lanes), "a kept lane outlived its link");
	shell_release(&b);
	no_harm(&a, &b, 1);             /* the administrator's teardown over the held frame */
	fini(&a, &b);
}

/* The core's R4 and the back end's paths_on: at trust level 0 no path before a receive descriptor (-EAGAIN, the
 * lane left in RINGS), the paths once one is posted; a refused activation fails the claim and lets the lane go
 * (rings stopped, freed); a claim right after succeeds. */
static void t_claim_order(void)
{
	struct mac a, b;
	struct rdmany_tb_claim rq = mac_rq(64, 9, 9);
	struct rdmany_tb_post_entry e = { .slot = 0, .word = 0 };
	struct lcore_lane *ln;
	unsigned int e0;
	bool ad = true;
	int s, f;

	macs(&a, &b);
	CHECK(lcore_claim(&a.pos, &rq, &a, false, &ln, &ad) == 0 && !ad && lcore_start(ln) == 0, "claim, rings");
	e0 = nev;
	CHECK(lcore_paths(ln) == -EAGAIN && ln->state == RDMANY_TB_ST_RINGS && !ln->paths_on &&
	      ev_find(EV_PATHS_ON, 0, e0) < 0 && ev_find(EV_PATHS_ACT, 0, e0) < 0, "paths before any receive descriptor");
	CHECK(lcore_post(ln, RDMANY_TB_RING_RX, 1, &e) == 0, "one receive descriptor");
	CHECK(lcore_paths(ln) == 0 && ln->state == RDMANY_TB_ST_QUIET && ev_find(EV_PATHS_ACT, 0, e0) > ev_find(EV_RX_IDX_WRITE, 0, e0),
	      "the paths once a descriptor is there");
	lcore_release(ln);
	grace_end(&a);
	CHECK(list_empty(&a.pos.lanes), "released, the grace passed");

	a.paths_fail = true;
	e0 = nev;
	CHECK(shell_claim(&a, 64, 9, &ad) == -EIO && !a.ln && list_empty(&a.pos.lanes), "a refused activation fails the claim");
	s = ev_find(EV_STOP, 0, e0);
	f = ev_find(EV_FREE, 0, e0);
	CHECK(ev_find(EV_PATHS_ON, 0, e0) >= 0 && s > ev_find(EV_PATHS_ON, 0, e0) && f > s && ev_find(EV_PATHS_OFF, 0, e0) < 0,
	      "after a refused activation: rings stopped %d, freed %d", s, f);
	a.paths_fail = false;
	CHECK(shell_claim(&a, 64, 9, &ad) == 0 && !ad && state(a.ln) == RDMANY_TB_ST_QUIET, "a claim after it");
	shell_release(&a);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* A claim made while the peer sends (found on the bench with the paths first: 2 to 32 of 255 descriptors lost). The
 * peer's frames wait at the peer (end-to-end flow control, `hold`) while this end has no path. With the core's order
 * none can land during the claim's posting: the answer gives the whole ring (tail 0, head ring - 1), the
 * frames land after the paths from descriptor 0, where the owner's view starts, and the last post hears them. With
 * the paths first (the paths-first back end, and the fallback when a queue refuses to start before its paths:
 * `queue_needs_paths`) they land while the descriptors are posted and the next post reaps them: an answer at the
 * kernel's tail before the last post would leave the first 32 behind its tail, never handed out, the ring short by as
 * many for the lane's life; the answer at the ring's first descriptor (where the kernel's posting began) hands all 40
 * to the owner, and the ring is whole once it gives their descriptors back. */
static void t_claim_peer_sending(void)
{
	static const char *const names[] = { "the core's order", "the paths-first back end",
					     "the fallback, a queue refused" };
	struct mac a, b;
	int how, k, done;
	unsigned long d0;
	u32 given, i;

	for (how = 0; how < 3; how++) {
		macs(&a, &b);
		a.hold = true;
		hello2(&a, &b);
		shell_release(&b);              /* b's process ends; its drained lane goes at the grace's end */
		grace_end(&b);
		for (k = 0; k < 40; k++)
			CHECK(send1(a.ln, 1 + (u32)k) == 0, "a's frame %d", k);
		pump(&a, &b);
		CHECK(lcore_tx_pending(a.ln) == 40, "a's 40 frames wait: %u", lcore_tx_pending(a.ln));
		b.paths_first = how == 1;
		b.queue_needs_paths = how == 2;
		d0 = a.delivered;
		CHECK(shell_claim_full(&b, 64, 9, 9, false, false, &a, NULL) == 0, "b claims while a sends (%s)", names[how]);
		given = (b.ans_rx_head + 64 - b.ans_rx_tail) % 64;
		CHECK(how != 2 || b.sl->paths_first_used, "%s: the fallback did not run", names[how]);
		if (!how) {
			/* none during the posting; they land once the paths are up (62 descriptors given), before the last
			 * post, whose reap moves the kernel's tail past them and hears them */
			CHECK(b.pre_paths == d0 && !b.reaped, "%lu frames landed during the claim's posting, %u reaped by it",
			      b.pre_paths - d0, b.reaped);
			CHECK(a.delivered - d0 == 40, "%lu of a's frames landed after the paths", a.delivered - d0);
			CHECK(b.ans_prelast_rx_tail == 0, "the kernel's tail before the last post %u", b.ans_prelast_rx_tail);
		} else {
			/* the first 32 land during the posting and the second post reaps them; the last 8 land in its own
			 * descriptors, the last post reaps them and hears them (lcore_paths cleared `heard` before) */
			CHECK(b.pre_paths - d0 == 40 && b.reaped == 32, "%s: %lu frames landed during the claim's posting, %u reaped",
			      names[how], b.pre_paths - d0, b.reaped);
			CHECK(b.ans_prelast_rx_tail == 32, "%s: the kernel's tail before the last post %u (an answer there: "
			      "31 descriptors given, 32 frames lost)", names[how], b.ans_prelast_rx_tail);
		}
		/* every way: the answer's tail at descriptor 0, the whole ring given, all 40 frames from it on */
		CHECK(b.ans_rx_tail == 0 && b.ans_rx_head == 63 && given == 63, "%s: answered tail %u head %u", names[how],
		      b.ans_rx_tail, b.ans_rx_head);
		CHECK(b.ln->state == RDMANY_TB_ST_HEARD && b.ln->krx.tail == 40, "%s: state %u, the kernel's tail %u",
		      names[how], b.ln->state, b.ln->krx.tail);
		for (i = 0, done = 0; i < 64; i++)
			done += (b.sl->rxd[(b.ans_rx_tail + i) % 64].word & RDMANY_TB_D_DONE) != 0;
		CHECK(done == 40 && (b.sl->rxd[b.ans_rx_tail].word & RDMANY_TB_D_DONE), "%s: %d frames from the answer's tail on",
		      names[how], done);
		/* the owner takes them and gives their 40 descriptors back: the ring is whole again */
		for (i = 0; i < 40; i++) {
			struct rdmany_tb_post_entry e = { .slot = (63 + i) % 64, .word = 0 };

			CHECK(lcore_post(b.ln, RDMANY_TB_RING_RX, 1, &e) == 0, "%s: descriptor %u given back", names[how], i);
		}
		CHECK((b.ln->krx.head + 64 - b.ln->krx.tail) % 64 == 63, "%s: the ring after the give-back: head %u tail %u",
		      names[how], b.ln->krx.head, b.ln->krx.tail);
		shell_release(&b);
		shell_release(&a);
		no_harm(&a, &b, 0);
		fini(&a, &b);
	}
}

/* A receive ring whose software index the family leaves at 5, not 0, at its start: the kernel's posting (which
 * begins at the core's index, 0) is refused and the lane let go; the eager claim's fill begins at the ring's own
 * index and its answer says so. */
static void t_ring_start_index(void)
{
	struct mac a, b;
	bool ad = true;
	u32 i;

	macs(&a, &b);
	a.rx_start_at = 5;
	CHECK(shell_claim(&a, 64, 9, &ad) == -EIO && !a.ln && list_empty(&a.pos.lanes) &&
	      ev_find(EV_PATHS_ACT, 0, 0) < 0, "a kernel posting that would not begin at the ring's index");
	CHECK(shell_claim_full(&a, 64, 9, 9, false, true, NULL, &ad) == 0 && !ad, "the eager claim");
	CHECK(a.ans_rx_tail == 5 && a.ans_rx_head == 4 && (a.sl->rx_word & 0xFFFF) == 4, "answered tail %u head %u, index %u",
	      a.ans_rx_tail, a.ans_rx_head, a.sl->rx_word & 0xFFFF);
	for (i = 0; i < 63; i++) {
		u32 d = (5 + i) % 64;

		CHECK(a.sl->rxd[d].addr == a.sl->rx_base + (u64)d * RDMANY_TB_FRAME && (a.sl->rxd[d].word & RDMANY_TB_D_POSTED),
		      "descriptor %u", d);
	}
	CHECK(!(a.sl->rxd[4].word & RDMANY_TB_D_POSTED), "the descriptor kept empty was written");
	CHECK(shell_claim(&b, 64, 9, NULL) == 0 && send1(b.ln, 0) == 0, "b probes");
	pump(&a, &b);
	CHECK(a.sl->rxd[5].word & RDMANY_TB_D_DONE, "b's frame is not at the answer's tail");
	a.regs_mapped = true;
	shell_release(&a);
	if (lane_of(&a))
		lcore_teardown_parked(&a.pos, 9, 9);
	shell_release(&b);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* A family that refuses to start a queue before its paths are active: hw_mac.cpp activates them first and starts
 * again (the paths-first order, INFO's RTBM_INFO_PATHS_FIRST); the claim succeeds, paths_on has nothing left to do, the
 * lane works. */
static void t_queue_needs_paths(void)
{
	struct mac a, b;
	bool ad = true;
	int p, w;

	macs(&a, &b);
	a.queue_needs_paths = true;
	CHECK(shell_claim(&a, 64, 9, &ad) == 0 && !ad && a.sl->paths_first_used, "the claim with the fallback");
	p = ev_find(EV_PATHS_ACT, 0, 0);
	w = ev_find(EV_RX_IDX_WRITE, 0, 0);
	CHECK(p >= 0 && w > p && ev_count(EV_PATHS_ACT, 0, 0) == 1 && ev_find(EV_PATHS_ON, 0, 0) > w,
	      "fallback: router %d, receive index %d, paths_on %d", p, w, ev_find(EV_PATHS_ON, 0, 0));
	CHECK(shell_claim(&b, 64, 9, NULL) == 0 && !b.sl->paths_first_used, "b, with the core's order");
	CHECK(send1(a.ln, 0) == 0, "a's probe");
	pump(&a, &b);
	CHECK(state(b.ln) == RDMANY_TB_ST_HEARD && send1(b.ln, 0) == 0, "b heard a, answers");
	pump(&a, &b);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD, "a heard b");
	shell_release(&a);
	shell_release(&b);
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* ---- a previous owner's data (H4) ---------------------------------------------------------------------------
 *
 * What an adopter may map in ring mode (MAP, rdmany_tb.cpp doMap): the transmit and receive buffers, both descriptor
 * rings, the register pages (index words only) and the service's status page (the core's counters, copied). The
 * scenarios below are written so that they build against the core before the fix too (`make laneclear-base`: no
 * buf_clear in the back end), where they fail. */

/* the owner's process at trust 2: one transmit descriptor of its own, `len` bytes from device address `addr` */
static void proc_send_at(struct mac *m, u64 addr, u32 len)
{
	struct sim_lane *sl = m->sl;
	struct rdmany_tb_desc *d = &sl->txd[m->p_txh];

	d->addr = addr;
	d->time = 0;
	d->word = (len & RDMANY_TB_D_LEN_MASK) | (1u << RDMANY_TB_D_SOF_SHIFT) | (2u << RDMANY_TB_D_EOF_SHIFT) |
		  RDMANY_TB_D_POSTED;
	m->p_txh = (m->p_txh + 1) % sl->size;
	if (m->regs_mapped)
		sl->tx_word = m->p_txh << 16;
}

/* ... and one receive descriptor of its own, at the software index it holds (the receive word's low half) */
static void proc_rx_post_at(struct mac *m, u64 addr)
{
	struct sim_lane *sl = m->sl;
	u32 sw = (sl->rx_word & 0xFFFF) % sl->size;
	struct rdmany_tb_desc *d = &sl->rxd[sw];

	d->addr = addr;
	d->time = 0;
	d->word = RDMANY_TB_D_POSTED;
	if (m->regs_mapped)
		sl->rx_word = (sw + 1) % sl->size;
}

/* the bytes of [b, b + len) equal to one of `pats` */
static u64 lc_scan(const uint8_t *b, u64 len, const uint8_t *pats, unsigned int npat)
{
	u64 i, n = 0;
	unsigned int p;

	for (i = 0; i < len; i++)
		for (p = 0; p < npat; p++)
			n += b[i] == pats[p];
	return n;
}

/* the shell's registration handed to the lane at its owner's release (ringRelease, lcore_orphan_add): the region stays
 * mapped for the controller until the core says no descriptor can reach it */
static struct mac *lc_orphan_mac;
static int lc_orphan_released;

static void lc_orphan_release(struct lcore_orphan *o)
{
	(void)o;
	lc_orphan_released++;
	if (lc_orphan_mac)
		lc_orphan_mac->reg = NULL;      /* unmapped: a frame landing there now is an IOMMU fault */
}

/* the shell's bound on a park whose frames do not leave (ringParkBound, RTBM_PARK_TEARDOWN_MS), at `now` */
static unsigned int shell_park_bound(struct mac *m, u64 now)
{
	struct lcore_lane *ln;
	u32 id = 0, ho = 0, hi = 0, pending = 0;
	bool found = false;

	mutex_lock(&m->pos.lock);
	list_for_each_entry(ln, &m->pos.lanes, node)
		if (!ln->owner && ln->state == RDMANY_TB_ST_PARKED && !ln->lost) {
			found = true;
			id = ln->id;
			ho = ln->hop_out;
			hi = ln->hop_in;
			mutex_lock(&ln->lock);
			pending = lcore_tx_pending(ln);
			mutex_unlock(&ln->lock);
		}
	mutex_unlock(&m->pos.lock);
	if (!found || !pending) {
		m->park_lane = 0;
		return 0;
	}
	if (m->park_lane != id || pending < m->park_pending) {
		m->park_lane = id;
		m->park_pending = pending;
		m->park_since = now;
		return RTBM_PARK_TEARDOWN_MS;
	}
	if (now - m->park_since < RTBM_PARK_TEARDOWN_MS)
		return (unsigned int)(RTBM_PARK_TEARDOWN_MS - (now - m->park_since));
	lcore_teardown_parked(&m->pos, ho, hi);
	m->park_lane = 0;
	m->park_expired++;
	return 0;
}

/* The must-fail scenario: the owner A, at trust 2 with a registered region, sends and receives a pattern and leaves
 * its lane kept, every receive descriptor it aimed at the region filled (one still posted there makes the lane
 * foreign: t_rx_foreign_ring); frames come while nobody owns it, and while the adoption clears it; B adopts and reads
 * every map */
static void t_laneclear_ring(void)
{
	static const uint8_t pats[] = { 0xA1, 0xA2, 0xA3, 0xA5 };
	struct mac a, b;
	struct lcore_lane *ln;
	u64 tx_posted, sunk;
	uint8_t *region;
	bool ad = false;
	u32 s, i, head;

	macs(&a, &b);
	a.pos.keep_paths = true;        /* the shell, after an administrator's claim with RTBM_CLAIM_KEEP */
	hello2(&a, &b);
	/* A's sends of its pattern through the kernel (0xA1), and b's to A (0xA2), which land in A's receive slots */
	for (s = 1; s <= 8; s++) {
		memset(a.sl->txb + (u64)s * RDMANY_TB_FRAME, 0xA1, RDMANY_TB_FRAME);
		memset(b.sl->txb + (u64)s * RDMANY_TB_FRAME, 0xA2, RDMANY_TB_FRAME);
		CHECK(send1(a.ln, s) == 0 && send1(b.ln, s) == 0, "the patterns' frames %u", s);
	}
	pump(&a, &b);
	CHECK(lc_scan(a.sl->rxb, a.sl->rx_len, pats + 1, 1) >= 8 * 64, "b's frames did not land in A's receive slots");
	/* A takes the rings (trust 2) and registers a region (0xA3): sends from it, receives into it */
	a_unlocks(&a);
	a.reg_len = 16 * RDMANY_TB_FRAME;
	a.reg = region = calloc(1, a.reg_len);
	a.reg_base = 0x7000000000ull;
	memset(a.reg, 0xA3, a.reg_len);
	for (i = 0; i < 4; i++)
		proc_send_at(&a, a.reg_base + (u64)i * RDMANY_TB_FRAME, 0);
	head = (a.sl->rx_word & 0xFFFF) % a.sl->size;
	for (i = 0; i < 4; i++)
		proc_rx_post_at(&a, a.reg_base + (u64)(8 + i) * RDMANY_TB_FRAME);
	/* b fills every receive descriptor A's ring had posted before and the four of the region's (one turn of the
	 * ring minus the nine frames already in, plus four) */
	for (s = 0; s < 64 - 1 - 9 + 4; s++) {
		memset(b.sl->txb + (u64)(10 + s) * RDMANY_TB_FRAME, 0xA2, RDMANY_TB_FRAME);
		CHECK(send1(b.ln, 10 + s) == 0, "b's frame %u", s);
	}
	pump(&a, &b);
	CHECK(b.delivered >= 4 && a.sl->rxd[head].addr == a.reg_base + 8 * RDMANY_TB_FRAME &&
	      (a.sl->rxd[head].word & RDMANY_TB_D_DONE) && (a.sl->rxd[(head + 3) % 64].word & RDMANY_TB_D_DONE),
	      "the region's receive descriptors were not all filled");
	/* A's process ends: the shell takes its maps back (no registration is under a descriptor any more), then the
	 * core keeps the drained lane with its paths (keep_paths) */
	ln = a.ln;
	shell_release(&a);
	CHECK(lane_of(&a) == ln && ln->state == RDMANY_TB_ST_PARKED && lcore_tx_pending(ln) == 0, "A's lane not kept");
	/* while nobody owns it: the sink gives back what comes (0xA5) */
	lcore_pos_janitor(&a.pos);
	for (s = 0; s < 3; s++) {
		memset(b.sl->txb + (u64)(100 + s) * RDMANY_TB_FRAME, 0xA5, RDMANY_TB_FRAME);
		CHECK(send1(b.ln, 100 + s) == 0, "a frame for nobody %u", s);
	}
	pump(&a, &b);
	lcore_pos_janitor(&a.pos);
	CHECK(lc_scan(a.sl->rxb, a.sl->rx_len, pats + 3, 1) >= 3 * 64, "the frames for nobody did not land in A's slots");
	tx_posted = ln->status->tx_posted;
	sunk = ln->status->sunk;
	CHECK(ln->status->posts > 0, "the previous owner's posts were not counted");
	/* and two more that land while the adoption clears the receive buffer */
	for (s = 0; s < 2; s++) {
		memset(b.sl->txb + (u64)(110 + s) * RDMANY_TB_FRAME, 0xA5, RDMANY_TB_FRAME);
		CHECK(send1(b.ln, 110 + s) == 0, "a frame during the adoption %u", s);
	}
	a.pump_in_clear = true;
	CHECK(shell_claim(&a, 64, 9, &ad) == 0 && ad && a.ln == ln, "B did not adopt A's kept lane");
	a.pump_in_clear = false;
	/* B's maps: the two buffers */
	CHECK(lc_scan(a.sl->txb, a.sl->tx_len, pats, 4) == 0, "B's transmit map holds the previous owner's bytes: %llu",
	      (unsigned long long)lc_scan(a.sl->txb, a.sl->tx_len, pats, 4));
	CHECK(lc_scan(a.sl->rxb, a.sl->rx_len, pats, 4) == 0,
	      "B's receive map holds the previous owner's bytes, or bytes that came for nobody: %llu",
	      (unsigned long long)lc_scan(a.sl->rxb, a.sl->rx_len, pats, 4));
	/* the descriptor rings: every transmit descriptor aimed at the lane's own slot, done, nothing of A's word;
	 * every receive descriptor not posted, and every one the kernel gave back, at its own slot */
	for (i = 0; i < 64; i++) {
		struct rdmany_tb_desc *t = &a.sl->txd[i], *r = &a.sl->rxd[i];

		CHECK(t->addr == a.sl->tx_base + (u64)i * RDMANY_TB_FRAME && t->word == RDMANY_TB_D_DONE && !t->time,
		      "transmit descriptor %u: address %#llx word %#x", i, (unsigned long long)t->addr, t->word);
		CHECK(r->addr == a.sl->rx_base + (u64)i * RDMANY_TB_FRAME &&
		      (r->word == RDMANY_TB_D_POSTED || r->word == 0 || (r->word & RDMANY_TB_D_DONE)),
		      "receive descriptor %u: address %#llx word %#x", i, (unsigned long long)r->addr, r->word);
		CHECK(r->addr < a.reg_base || r->addr >= a.reg_base + a.reg_len,
		      "receive descriptor %u still names the previous owner's region", i);
	}
	/* the status page: the previous owner's counts of commands from 0, the lane's counts of frames kept */
	CHECK(!ln->status->posts && !ln->status->kicks && ln->status->tx_posted == tx_posted && ln->status->sunk >= sunk,
	      "the adopter's counters: posts %llu kicks %llu tx_posted %llu (was %llu)",
	      (unsigned long long)ln->status->posts, (unsigned long long)ln->status->kicks,
	      (unsigned long long)ln->status->tx_posted, (unsigned long long)tx_posted);
	CHECK(a.clears_whole == 2 && a.clears_part >= 2, "the core's clears: %u whole, %u partial", a.clears_whole,
	      a.clears_part);
	/* B's own traffic from here on: b's next frame lands intact, its slot's tail zero */
	memset(b.sl->txb + 120ull * RDMANY_TB_FRAME, 0xB2, RDMANY_TB_FRAME);
	CHECK(send1(b.ln, 120) == 0, "b's frame to B");
	pump(&a, &b);
	CHECK(state(a.ln) == RDMANY_TB_ST_HEARD && lc_scan(a.sl->rxb, a.sl->rx_len, (const uint8_t *)"\xB2", 1) == 64,
	      "B did not hear b's frame, or not all of it");
	shell_release(&a);
	shell_release(&b);
	no_harm(&a, &b, 0);
	free(region);
	fini(&a, &b);
}

/* M13 (the other direction): A, at trust 2, leaves receive descriptors aimed at its registered region posted. A lane
 * whose receive ring may still write outside its own buffer is never handed over (the core's lcore_rx_foreign()): kept
 * and drained, it goes at its owner's release; parked over a frame, the claim waits (-EAGAIN) and the lane goes once
 * drained; the next claim is fresh, never adopted, and no frame of the next peer reaches A's region */
static void t_rx_foreign_ring(void)
{
	static const uint8_t pats[] = { 0xB2 };
	static struct lcore_orphan orphan;
	struct mac a, b;
	uint8_t *region;
	bool ad = true;
	u32 i, s;
	int round;

	for (round = 0; round < 2; round++) {
		macs(&a, &b);
		a.pos.keep_paths = true;        /* kept: an administrator's claim */
		a.hold = round == 1;            /* round 1: A's last frame stays queued toward a peer with no lane */
		hello2(&a, &b);
		a_unlocks(&a);
		a.reg_len = 8 * RDMANY_TB_FRAME;
		a.reg = region = calloc(1, a.reg_len);
		a.reg_base = 0x7100000000ull;
		/* the ring's free descriptors (b's hello used one) aimed at the region, which stay posted */
		proc_rx_post_at(&a, a.reg_base);
		CHECK(a.sl->rxd[63].addr == a.reg_base, "the steered descriptor not where the process left it");
		lc_orphan_mac = &a;
		lc_orphan_released = 0;
		memset(&orphan, 0, sizeof(orphan));
		orphan.release = lc_orphan_release;
		if (round == 1) {
			shell_release(&b);      /* the peer's process ends: A's next frame finds no path */
			grace_end(&b);
			proc_send_at(&a, a.sl->tx_base + 5 * RDMANY_TB_FRAME, 64);
			pump(&a, &b);
		}
		CHECK(lcore_orphan_add(a.ln, &orphan), "round %d: the registration was not held by the lane", round);
		shell_release(&a);
		if (round == 0) {
			/* at the release itself: the test reads a ring the process drove from the controller's index word (the
			 * core at 0561fbb; at 0de9948 the lane stayed kept until the janitor's first pass) */
			CHECK(list_empty(&a.pos.lanes) && lc_orphan_released == 1,
			      "round 0: a kept, drained lane aimed outside its buffer was not torn down at its release: lanes %d, "
			      "released %d", !list_empty(&a.pos.lanes), lc_orphan_released);
		} else {
			CHECK(lane_of(&a) && lcore_tx_pending(lane_of(&a)) == 1, "round 1: not parked over its frame");
			CHECK(shell_claim(&a, 64, 9, &ad) == -EAGAIN && !a.ln, "round 1: the claim over the frame");
			CHECK(shell_claim(&b, 64, 9, NULL) == 0, "round 1: the peer's next process");
			pump(&a, &b);           /* A's frame leaves into b's new lane */
			lcore_pos_janitor(&a.pos);
			CHECK(list_empty(&a.pos.lanes) && lc_orphan_released == 1,
			      "round 1: the foreign lane was not torn down at the pass that found it drained");
		}
		/* the next claim: fresh, with zeroed buffers and its own descriptors */
		CHECK(shell_claim(&a, 64, 9, &ad) == 0 && !ad, "round %d: the next claim adopted the foreign lane", round);
		for (i = 0; i < 63; i++)
			CHECK(a.sl->rxd[i].addr == a.sl->rx_base + (u64)i * RDMANY_TB_FRAME,
			      "round %d: the fresh lane's receive descriptor %u", round, i);
		/* the next peer speaks: its frames land in the new owner's slots, never in A's region */
		for (s = 0; s < 4; s++) {
			memset(b.sl->txb + (u64)(20 + s) * RDMANY_TB_FRAME, 0xB2, RDMANY_TB_FRAME);
			send1(b.ln, 20 + s);
			pump(&a, &b);
		}
		CHECK(lc_scan(region, 8 * RDMANY_TB_FRAME, pats, 1) == 0, "round %d: the next peer's bytes in A's region",
		      round);
		CHECK(lc_scan(a.sl->rxb, a.sl->rx_len, pats, 1) >= 64, "round %d: the new owner did not get the next peer's frame",
		      round);
		shell_release(&a);
		shell_release(&b);
		no_harm(&a, &b, 0);
		free(region);
		fini(&a, &b);
		lc_orphan_mac = NULL;
	}
}

/* A leaves with frames toward a peer that never takes them: the claim waits (-EAGAIN), the shell's bound tears the
 * parked lane down over them, and the next claim makes a fresh, zeroed lane */
static void t_park_bound_ring(void)
{
	static const uint8_t pats[] = { 0xA1 };
	struct mac a, b;
	bool ad = true;
	u64 t0 = 500000;
	unsigned int d;
	u32 s;

	macs(&a, &b);
	a.hold = true;          /* the question F4 answered "held": frames toward an end with no path stay queued */
	hello2(&a, &b);
	shell_release(&b);
	grace_end(&b);
	for (s = 1; s <= 3; s++) {
		memset(a.sl->txb + (u64)s * RDMANY_TB_FRAME, 0xA1, RDMANY_TB_FRAME);
		CHECK(send1(a.ln, s) == 0, "A's frame %u", s);
	}
	pump(&a, &b);
	shell_release(&a);
	CHECK(lane_of(&a) && lcore_tx_pending(lane_of(&a)) == 3, "not parked over three frames");
	CHECK(shell_claim(&a, 64, 9, &ad) == -EAGAIN && !a.ln, "B adopted the lane over A's frames");
	CHECK((d = shell_park_bound(&a, t0)) == RTBM_PARK_TEARDOWN_MS, "the bound's first look: %u", d);
	lcore_pos_janitor(&a.pos);
	CHECK((d = shell_park_bound(&a, t0 + 1000)) == RTBM_PARK_TEARDOWN_MS - 1000 && lane_of(&a), "1 s: %u", d);
	CHECK(shell_claim(&a, 64, 9, &ad) == -EAGAIN, "B adopted the lane before the bound");
	CHECK(shell_park_bound(&a, t0 + RTBM_PARK_TEARDOWN_MS) == 0 && !lane_of(&a) && a.park_expired == 1,
	      "the lane whose frames never left was not torn down at the bound");
	CHECK(shell_claim(&a, 64, 9, &ad) == 0 && !ad && lc_scan(a.sl->txb, a.sl->tx_len, pats, 1) == 0,
	      "the next claim did not make a fresh, zeroed lane");
	/* the independent read's finding 3: a lane watched for 1.9 s drains, is adopted, used and parked again with as many
	 * frames, all between two passes; the bound must start again for its new frames, not tear it down at once */
	CHECK(send1(a.ln, 1) == 0, "the new owner's probe");
	pump(&a, &b);
	shell_release(&a);
	CHECK(lane_of(&a) && lcore_tx_pending(lane_of(&a)) == 1, "parked over the probe");
	t0 += 10000;
	CHECK(shell_park_bound(&a, t0) == RTBM_PARK_TEARDOWN_MS, "the watch of the probe's park");
	CHECK(shell_claim(&b, 64, 9, NULL) == 0, "b takes the probe");
	pump(&a, &b);
	CHECK(shell_claim(&a, 64, 9, &ad) == 0 && ad, "the drained lane adopted");
	CHECK(send1(a.ln, 2) == 0, "the next owner's frame");
	shell_release(&b);
	grace_end(&b);
	pump(&a, &b);
	shell_release(&a);
	CHECK(lane_of(&a) && lcore_tx_pending(lane_of(&a)) == 1, "parked again over one frame");
	CHECK(shell_park_bound(&a, t0 + RTBM_PARK_TEARDOWN_MS - 100) == RTBM_PARK_TEARDOWN_MS && lane_of(&a),
	      "the bound tore down the next owner's lane at once, over its first frame");
	CHECK(shell_park_bound(&a, t0 + 2 * RTBM_PARK_TEARDOWN_MS) == 0 && !lane_of(&a) && a.park_expired == 2,
	      "the next owner's park was not ended at its own bound");
	no_harm(&a, &b, 2);     /* the two teardowns over pending frames: the bound's */
	fini(&a, &b);
}

#ifndef LANECLEAR_BASE  /* `make laneclear-base`: the core before the fix has neither rx_held nor lanes_max */
/* ---- two options of the link core on a Mac ------------------------------------------------------------------
 *
 * rx_last_after_paths (an option of the link core): before a fresh lane's paths the core shows the
 * controller all its receive descriptors but the last, and lcore_paths shows the last; the shell's claim does the
 * same itself (ringClaimL), in both claim forms. A fresh lane's receive index is written after its paths
 * exactly once, and it shows the whole ring (index ring - 1): with the shell's order and the core's option off, in
 * both forms. With both on, the kernel's form writes it twice after the paths (the core shows ring - 2 at lcore_paths,
 * calling it the last, then the shell's last post shows ring - 1); the eager claim's form is out of the core's
 * reach (the process owns the index: lcore_kick). The other way the two could be combined, the core's option on and
 * the shell posting every descriptor before the paths, also writes it once (the kernel's form only), and is checked
 * here so that the note's comparison stands on a run of both. */
static void t_rx_last_once(void)
{
	static const char *const forms[] = { "the kernel's posting", "the eager claim (RTBM_CLAIM_EAGER)" };
	struct rdmany_tb_claim rq = mac_rq(64, 9, 9);
	struct mac a, b;
	struct lcore_lane *ln;
	unsigned int after;
	bool ad = true;
	int form, opt, p;

	CHECK(lcore_rx_last_after_paths == 0, "the shell's rx_last_after_paths is %d, not 0", lcore_rx_last_after_paths);
	for (opt = 0; opt < 2; opt++)
		for (form = 0; form < 2; form++) {
			macs(&a, &b);
			lcore_rx_last_after_paths = opt;
			kshim_watch = "(rx_last_after_paths)";
			kshim_watched = 0;
			CHECK(shell_claim_full(&a, 64, 9, 9, false, form == 1, NULL, &ad) == 0 && !ad, "%s, option %d: the claim",
			      forms[form], opt);
			p = ev_find(EV_PATHS_ON, 0, 0);
			after = p < 0 ? 0 : ev_count(EV_RX_IDX_WRITE, 0, (unsigned int)p);
			CHECK(p >= 0 && (a.sl->rx_word & 0xFFFF) == 63, "%s, option %d: paths_on at %d, the index shown at the end %u",
			      forms[form], opt, p, a.sl->rx_word & 0xFFFF);
			if (opt && !form) {
				/* both orders at once: doubled */
				CHECK(after == 2 && a.rx_at_paths == 61 && kshim_watched == 1,
				      "both orders: %u receive index writes after the paths, %u shown at the paths, %u core lines",
				      after, a.rx_at_paths, kshim_watched);
			} else {
				CHECK(after == 1 && a.rx_at_paths == 62 && !kshim_watched,
				      "%s, option %d: %u receive index writes after the paths (1), %u shown at the paths (62), %u core lines",
				      forms[form], opt, after, a.rx_at_paths, kshim_watched);
			}
			if (!form) {
				/* the lane works: b probes, a hears it in descriptor 0 and answers */
				CHECK(shell_claim(&b, 64, 9, NULL) == 0 && send1(b.ln, 0) == 0, "%s, option %d: b probes",
				      forms[form], opt);
				pump(&a, &b);
				CHECK(state(a.ln) == RDMANY_TB_ST_HEARD && (a.sl->rxd[0].word & RDMANY_TB_D_DONE) &&
				      send1(a.ln, 0) == 0, "%s, option %d: a heard b", forms[form], opt);
				pump(&a, &b);
				CHECK(state(b.ln) == RDMANY_TB_ST_HEARD, "%s, option %d: b heard a", forms[form], opt);
				shell_release(&a);
				shell_release(&b);
			} else {
				a.regs_mapped = true;
				shell_release(&a);
				if (lane_of(&a))
					lcore_teardown_parked(&a.pos, 9, 9);
			}
			lcore_rx_last_after_paths = 0;
			kshim_watch = NULL;
			no_harm(&a, &b, 0);
			fini(&a, &b);
		}

	/* the other combination: the core's option on, every receive descriptor posted by the kernel before the paths */
	macs(&a, &b);
	lcore_rx_last_after_paths = 1;
	kshim_watch = "(rx_last_after_paths)";
	kshim_watched = 0;
	CHECK(lcore_claim(&a.pos, &rq, &a, false, &ln, &ad) == 0 && !ad && lcore_start(ln) == 0, "the core's form: claim, rings");
	CHECK(post_rx_pumped(ln, 0, 63, NULL) == 0 && (a.sl->rx_word & 0xFFFF) == 62 && ln->rx_held,
	      "the core's form: 63 posted, %u shown", a.sl->rx_word & 0xFFFF);
	CHECK(lcore_paths(ln) == 0 && ln->state == RDMANY_TB_ST_QUIET && !ln->rx_held, "the core's form: the paths");
	p = ev_find(EV_PATHS_ON, 0, 0);
	after = p < 0 ? 0 : ev_count(EV_RX_IDX_WRITE, 0, (unsigned int)p);
	CHECK(after == 1 && a.rx_at_paths == 62 && (a.sl->rx_word & 0xFFFF) == 63 && kshim_watched == 1,
	      "the core's form: %u receive index writes after the paths, %u shown at the paths, %u at the end, %u core lines",
	      after, a.rx_at_paths, a.sl->rx_word & 0xFFFF, kshim_watched);
	lcore_release(ln);
	lcore_rx_last_after_paths = 0;
	kshim_watch = NULL;
	no_harm(&a, &b, 0);
	fini(&a, &b);
}

/* lanes_max (an option of the link core) is 0 on a Mac: no cap. A service holds one ring pair, so a lane
 * beside a parked one is the back end's -EBUSY whatever the cap. A cap of 1 would answer the core's -ENOSPC first, and
 * the shell's two answers to -EBUSY would stop there: the first-free walk (the next wire hop) and the REMAKE claim (the
 * drained parked lane taken down, then the claim again). */
static void t_lanes_max(void)
{
	struct mac a, b;
	bool ad = true;
	int cap, ret;

	CHECK(lcore_lanes_max == 0, "the shell's lanes_max is %d, not 0", lcore_lanes_max);
	for (cap = 0; cap < 2; cap++) {
		macs(&a, &b);
		lcore_lanes_max = cap;
		kshim_watch = "its lanes_max is";
		kshim_watched = 0;
		CHECK(lcore_pos_lanes_max(&a.pos) == (u32)cap, "cap %d: the core reads %u", cap, lcore_pos_lanes_max(&a.pos));
		hello2(&a, &b);
		a.pos.keep_paths = true;
		shell_release(&a);
		CHECK(lane_of(&a) && lane_of(&a)->state == RDMANY_TB_ST_PARKED && lane_of(&a)->hop_out == 9,
		      "cap %d: kept on wire hop 9", cap);
		CHECK(shell_claim2(&a, 64, 10, 10, false, &ad) == (cap ? -ENOSPC : -EBUSY), "cap %d: other wire hops", cap);
		CHECK(shell_claim_first_free(&a, 10, 64, &ad) == (cap ? -ENOSPC : -EBUSY), "cap %d: first free from 10", cap);
		ret = shell_remake(&a, 64, 10, &ad);
		if (!cap) {
			CHECK(ret == 0 && !ad && a.ln && a.ln->hop_out == 10 && !kshim_watched,
			      "no cap: the remake on other wire hops answered %d, %u cap lines", ret, kshim_watched);
			a.pos.keep_paths = false;
			shell_release(&a);
			grace_end(&a);
		} else {
			CHECK(ret == -ENOSPC && lane_of(&a) && lane_of(&a)->hop_out == 9 && kshim_watched == 3,
			      "a cap of 1: the remake answered %d, %u cap lines (3)", ret, kshim_watched);
			a.pos.keep_paths = false;
			CHECK(lcore_teardown_parked(&a.pos, 9, 9) == 0, "a cap of 1: the kept lane torn down");
		}
		CHECK(list_empty(&a.pos.lanes), "cap %d: lanes left at a", cap);
		lcore_lanes_max = 0;
		kshim_watch = NULL;
		shell_release(&b);
		no_harm(&a, &b, 0);
		fini(&a, &b);
	}
}
#endif

#define T(f) { #f, f }
static const struct { const char *name; void (*fn)(void); } scenarios[] = {
	T(t_claim_quiet_heard),
	T(t_release_pending),
	T(t_adopt),
	T(t_release_grace_ring),
	T(t_link_loss),
	T(t_link_loss_parked),
	T(t_peer_only_gone),
	T(t_eager_claim),
	T(t_hops),
	T(t_index_lag),
	T(t_keep),
	T(t_claim_order),
	T(t_claim_peer_sending),
	T(t_queue_needs_paths),
	T(t_ring_start_index),
	T(t_laneclear_ring),
	T(t_rx_foreign_ring),
	T(t_park_bound_ring),
#ifndef LANECLEAR_BASE
	T(t_rx_last_once),
	T(t_lanes_max),
#endif
};
#undef T

/* -v: the core's log lines; a scenario's name: that one alone (`make laneclear-base` runs the lane-clear ones each in
 * a process of its own, since against the core before the fix an earlier scenario may stop the program) */
int main(int argc, char **argv)
{
	const char *only = NULL;
	unsigned int i;
	int a;

	for (a = 1; a < argc; a++) {
		if (!strcmp(argv[a], "-v"))
			kshim_quiet = 0;
		else
			only = argv[a];
	}
	for (i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++)
		if (!only || !strcmp(only, scenarios[i].name))
			scenarios[i].fn();
	printf("ring mode against the link core: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
