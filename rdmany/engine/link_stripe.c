// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * link_stripe.c - one frame link (rdmany/link.h) over several lower links
 * to the same host: the two ring pairs of a cable between two AMD hosts, the
 * ring pairs of two cables, a Mac's two cables to one peer.
 *
 * Why. A ring pair of a host interface has a ceiling of its own (about
 * 1.45 GB/s on the AMD USB4 routers measured), and two ring pairs side by
 * side add up. A message that leaves on both at once takes about half the
 * time on the wire. the engine's design notes, section 16.
 *
 * A lower link is a "lane". This driver owns the lanes and shows the backend
 * (backend_link.c) one link. What travels on a lane is what the backend would
 * send on a plain link, with one exception: the hello's lane word (below).
 *
 * Units. What the backend sends is a sequence of units that each start with
 * its burst header (rdmany/wire.h): a single frame (hello, acknowledgement,
 * bye), a burst, or a burst and the raw frames its header announces. The
 * header carries the count of frames the sender sent before the unit (fseq),
 * the unit's own length, and the sender's session tag.
 *
 *   transmit  each unit goes whole on one lane. A unit that is not part of a
 *             spread store goes on the home lane (the first) while the link is
 *             idle (fewer than RDMANY_LANES_HOME frames not yet acknowledged by
 *             the peer, read from the acknowledgements in what comes back), so
 *             that a ping-pong of small messages is on one lane, in order, as
 *             on a plain link; with a backlog, units take the data lanes in
 *             turn, and a lane that has no room is passed over.
 *   receive   a lane delivers its frames in order. Between two units this
 *             driver looks at the first frame of every lane (the lane of the
 *             last unit first) and hands the backend the unit whose fseq is
 *             the next one; a unit that came early on another lane waits
 *             there. The backend sees one ordered stream, as from a plain link.
 *             A call that finds nothing polls each lane once (the lane of the
 *             last unit is not polled a second time), and a lane that carried
 *             none of the last LSTRIPE_ACTIVE units only at one such call in
 *             RDMANY_LANES_POLL, unless a lane holds an early unit (then every
 *             lane: the awaited one is elsewhere). While a unit is awaited,
 *             the frames behind an early one may be copied out of its lane
 *             (RDMANY_LANES_AHEAD), so that the lane's ring, and with end-to-end
 *             flow control its sender, keep going; they are handed out from
 *             the copy in their turn. A frame handed out from such a copy is
 *             readable until the next call into this driver, not for
 *             rx_window more frames: the backend, the only caller, applies a
 *             frame before it asks for the next.
 *
 * A message is spread because the backend cuts a store into bursts of the
 * size this driver offers (tx_get), and this driver sizes them from the store
 * (tx_plan): rounds of one short burst per data lane (RDMANY_LANES_UNIT frames,
 * two by default), then the rest in equal shares, one per lane. What counts
 * on a lane is bytes (a ring's ceiling is a cost per byte), so the lanes get
 * the same bytes, not the same frames: two lanes and a 51 KB row give each
 * lane 25.7 KB in three bursts. Short bursts keep the copies beside the
 * wire: a burst leaves while the next is being copied, and the receiver
 * copies one while the next arrives.
 *
 * What the two ends tell each other. Both use the same lane list; the rest is said in the hello: this
 * driver writes a lane word (wire.h: RDMANY_WIRE_F_LANES and `lanes`) into every hello
 * the backend sends through it: the lanes it holds, the lanes on which it has
 * heard the peer, the session it follows. At each sender a lane is
 *   off    while the peer has not said it holds it: nothing goes on it. Before
 *          the peer's first hello only lane 0 carries anything, so no frame
 *          waits in a ring toward a hop the peer has no path for;
 *   probe  once the peer holds it: only copies of this end's last hello go on
 *          it (behind the sequence wherever they land, so a lane that holds one
 *          back or loses it costs nothing). The backend's hellos, then copies
 *          of this driver's own, 20 ms apart doubling to 1 s, 32 at most and
 *          for 30 s at most, one at a time: none while the last still waits on
 *          the lane;
 *   on     once the peer's word says it has heard this end on it: data may go.
 * A receiver that first hears the peer on a lane sends a copy of its last hello
 * (the new word) on lane 0: a report, which the peer reads and drops as behind
 * the sequence. Copies and reports go only to a peer whose hello carried the
 * word: a plain link's backend would take a stale hello for lost frames. A
 * peer whose hello carries no word (an end at one lane, which is a plain
 * link) gets everything on lane 0.
 *
 * How many lanes toward this peer. A second ring pair pays only for a sender
 * whose rings add (each has a ceiling of its own: an AMD host router; the
 * link says RDMANY_LINK_CAP_RINGS_ADD), and only if the receiver holds it too. So,
 * unless RDMANY_LANES says otherwise, the lanes after a cable's first
 * are held toward a peer only where one of the two ends' rings add:
 *   - an end whose rings add says so in its hello (RDMANY_WIRE_F_RINGS_ADD), holds
 *     every lane it opened and sends on them all. Once the peer's word is
 *     final (written after the peer read this end's: it follows this end's
 *     session and has heard it), the lanes the peer does not hold are let go;
 *   - an end whose rings do not add (Intel, a Mac) sends on its home lane
 *     (on each cable's first lane where it joins several cables: two cables
 *     are two host interfaces, which add) and
 *     offers only each cable's first lane at first: its word leaves the
 *     others out, so no peer sends on them. At the first word of the peer it
 *     keeps those the peer holds if the peer's rings add (and offers them:
 *     the peer then probes them), and lets go of the others: two such ends
 *     keep one lane each.
 * A lane let go has carried nothing in either direction (nobody sends on a
 * lane before both ends hold it). It leaves the stripe at the next receive
 * poll, and its lower link is closed with the link, not then: that poll holds
 * the backend's lock on the message path, and a lane's close may take tens of
 * milliseconds (a Mac's extension tears a lane down in 82 to 92 ms, measured
 * on 2026-12-01). Closed there, at both ends one after the other, it held the
 * first messages of ibv_rc_pingpong between two Mac minis about 175 ms. Left
 * open, the lane costs its claim until the link closes and nothing else: no
 * frame goes on it either way, as on the lanes a peer at one lane leaves open
 * (below). On the Linux module its paths were never asked of the router (that
 * happens at a lane's first frame), and its release frees its rings without a
 * word to the router, on an AMD host interface too. No lane is opened late:
 * every lane is opened with the link, before the first hello. A peer whose
 * hello carries no word (a plain link) decides nothing: every lane stays open
 * and listened on. One line per link says how many lanes it holds toward the
 * peer and why.
 *
 * Starting, and a peer that starts again. Frames sent before the other end
 * listens are lost, lane by lane, so a count of units cannot be trusted
 * before the two ends know each other. The rules:
 *   - a hello goes on lane 0 and on every lane the peer holds (the same frame,
 *     the same fseq);
 *   - a receiver that knows no session takes hellos only, and takes the
 *     first: its session and fseq are the start. Copies that come later on
 *     the other lanes are behind the sequence and are dropped;
 *   - a hello of another session, on a lane that already carried the current
 *     one, is a peer that started again: the sequence starts over from it, and
 *     what this end knew of the peer's lanes with it. On a lane that has not
 *     carried the current session yet it is what an earlier process left
 *     there, and is dropped;
 *   - a unit that waits for an earlier one longer than a frame can take
 *     means a lane lost frames or stopped: after RDMANY_LANES_GAP_MS the link
 *     is reported broken. A hello in that position is taken after a shorter
 *     time (hellos may be lost before the two ends know each other, and the
 *     backend decides what a jump means).
 * A peer killed in the middle of a unit leaves this end as a plain link
 * would: the backend finds a frame of the wrong length and gives the link up.
 *
 * Lanes that cannot be had. Lane 0 is required: if it does not open, neither
 * does the link. A later lane that does not open is left out with a line. One
 * lane left costs nothing: open then returns the lower driver's own link and
 * this file is not on the path. Without RDMANY_LANES the lane list is
 * "-,11" (the plain link and the ring pair of tag 11), cut to what lane 0's
 * driver advises (struct rdmany_link_end lanes_dflt: one ring pair on an AMD host
 * interface whose module does not tear a second lane down at its owner's
 * release), then kept toward the peer as above. Whatever the list, no more
 * than lane 0's driver allows (struct rdmany_link_end lanes_max: the module's attribute
 * lanes_max, where root set one): asked for more, one line.
 *
 * Several cables (RDMANY_LANES_JOIN, or the provider's RDMANY_JOIN_DEVICES, which
 * names the cables in the spec "<cable>+<cable>"): the lanes are every cable with
 * every tag, cable by cable. Both ends must rank the cables alike: by their key,
 * "<lower domain UUID>|<higher>", the order of the Mac link's list and the
 * provider's. The lane word names each cable (its `fabric`); a cable whose
 * name differs from the peer's cable of the same rank goes to another host and
 * is never sent on.
 *
 * Stage R2 (backend_link.c). The link has RDMANY_LINK_CAP_R2 when every lane has it. A
 * damaged frame inside a unit being handed out is passed to the backend in
 * its place (rx_next, -EBADMSG); one where a unit begins cannot be placed in
 * the order and is passed at once, the lane's next frames that begin no unit
 * passing as strays. When the backend gives up what came after a unit and
 * waits for it to be sent again it says so (rx_rewind): that unit is the next
 * one again. A unit sent again goes on the home lane (the backend says so
 * with tx_want, and this driver offers a space of its size there); at the
 * receiver, a unit that reaches any lane's head out of turn after a rewind is
 * dropped until a unit is taken from the home lane: it was in flight before
 * what is sent again, go-back-N sends it again, and held it would hide what
 * comes behind it on its lane (a lane is first in, first out): the unit sent
 * again on the home lane, a request to send again on another. A unit missing
 * for LSTRIPE_R2_GAP_NS while a later one waits is reported lost when both ends
 * run stage R2 (their hellos say so), as a damaged frame would be; the
 * backend then asks for it and rewinds. Frames outside the sequence (TBW_F_NOSEQ: acknowledgements, requests
 * to send again) are handed out as soon as they reach a lane's head, and
 * count nothing on the way out.
 *
 * Not done here: zero copy (tx_raw, rx_place). Raw operations still work,
 * each whole on one lane (the raw frames follow their burst). Spreading one
 * over the lanes means cutting it into pieces announced one by one, as the
 * backend already does for routed links; see the docs.
 * Not possible as is: this driver under link_route.c. A relayed cable
 * carries bursts of several senders, each with its own fseq.
 *
 *   RDMANY_LANES=-,11    the lanes of a cable, as the "@<tag>" of the
 *                             lower driver's link names (Linux: the wire hop
 *                             of each ring pair); "-" is the plain name. One
 *                             entry ("-", or "off"): one lane, this driver
 *                             steps aside. Unset: "-,11" cut to the driver's
 *                             advice and kept toward the peer as above; set:
 *                             opened as asked and held whatever the peer's
 *                             rings (both ends must give it for two lanes
 *                             between ends whose rings do not add)
 *   RDMANY_LANES_SPREAD=0|1    data on every lane the peer has heard (1), or on
 *                             the home lane only (0). Default 1 where this
 *                             end's rings add (RDMANY_LINK_CAP_RINGS_ADD), else the
 *                             first lane of each cable the peer has heard:
 *                             with one cable the home lane alone; with several
 *                             (RDMANY_LANES_JOIN, the provider's join) one lane
 *                             per cable, because two cables are two host
 *                             interfaces, whose rates add where two ring pairs
 *                             of one interface do not (a Mac sends 5.5 GB/s on
 *                             two cables against 2.6 on one)
 *   RDMANY_LANES_HOME=N        frames not yet acknowledged under which a unit
 *                             stays on the home lane (default 16; 0: the lanes
 *                             in turn, unit by unit)
 *   RDMANY_LANES_JOIN=1        every cable the lower driver lists goes to the
 *                             same host: one link over the lanes of all
 *   RDMANY_LANES_UNIT=N        frames of a burst in the rounds of a store
 *                             (default 2, 2 to 32)
 *   RDMANY_LANES_SPLIT_MIN=N   a store is spread only if every data lane gets at
 *                             least N bytes of it (default 4096)
 *   RDMANY_LANES_GAP_MS=N      see above (default 2000)
 *   RDMANY_LANES_POLL=N        receive: a lane that carried none of the last
 *                             LSTRIPE_ACTIVE units is polled at one empty call in N
 *                             (every lane while one holds an early unit); 1:
 *                             every lane at every call; 0: the lane of the last
 *                             unit polled twice per empty call. Default: the first lane's driver's
 *                             advice (struct rdmany_link_end rx_poll_every: the Mac link),
 *                             else 1
 *   RDMANY_LANES_AHEAD=N       receive: while a unit is awaited, up to N frames
 *                             of each lane that holds an early one are copied
 *                             out of its ring (0: none, the lane waits with its
 *                             frames in the ring). Default: the first lane's
 *                             driver's advice (struct rdmany_link_end rx_ahead: the Mac link
 *                             in ring mode), else 0; at most LSTRIPE_AHEAD_MAX
 *   RDMANY_LANES_STATS=1       print each lane's counts when the link closes
 *                             (RDMANY_DEBUG=1 does too)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rdmany/link.h"
#include "rdmany/wire.h"

#define LSTRIPE_MAX_LANES   8
#define LSTRIPE_DRAIN       64u                     /* frames of one lane dropped per call at most */
#define LSTRIPE_UNIT_HDR    (sizeof(struct rdmany_wire_bhdr) + sizeof(struct rdmany_wire_op))        /* what a burst carries beside its share of a store */
#define LSTRIPE_UNIT_FREE   (16u * RDMANY_LINK_FRAME)       /* the space offered when no store is planned and several lanes take data */
#define LSTRIPE_HELLO_GAP_NS 30000000ull
#define LSTRIPE_R2_GAP_NS   5000000ull              /* stage R2: a unit missing this long while a later one waits is lost */
#define LSTRIPE_PROBE_FIRST_NS 20000000ull          /* a probe lane's copies: 20 ms apart, doubling ... */
#define LSTRIPE_PROBE_LAST_NS  1000000000ull        /* ... to 1 s */
#define LSTRIPE_PROBE_SAY   8u                      /* copies that left a lane the peer still has not said it heard: one line
						 * (about 2.3 s after the first) */
#define LSTRIPE_PROBE_MAX   32u                     /* copies on a lane the peer has not heard, per session, at most ... */
#define LSTRIPE_PROBE_GIVEUP_NS 30000000000ull      /* ... and for this long at most: a stalled AMD ring sends again
						 * within about 13 s, at its next credit sync (as measured) */
#define LSTRIPE_FAR_BEHIND  (1u << 30)              /* a hello this many frames old is not copied (fseq compares wrap) */
#define LSTRIPE_ACTIVE      16u                     /* a lane that delivered one of the last this many units is polled at every call */
#define LSTRIPE_AHEAD_MAX   1024u                   /* RDMANY_LANES_AHEAD at most: 4 MiB per lane */
#define LSTRIPE_WEDGE_NS    15000000000ull          /* a frame of this end standing on a lane the peer has not heard this end
						 * on, while the peer's units keep coming: past one credit sync (a stalled
						 * AMD ring sends again within about 13 s), a ring pair that takes nothing */

/* Frames of one lane taken out of its ring ahead of their turn (RDMANY_LANES_AHEAD), oldest first, and the copy of the
 * lane's head made before the first of them was taken. */
struct lstripe_store {
	uint32_t cap, first, n;         /* slots; the oldest frame kept, and how many */
	uint32_t *len;                  /* 0: a frame the lane reported damaged (stage R2), reported in its turn */
	uint8_t *buf;                   /* cap slots of RDMANY_LINK_FRAME bytes */
	uint8_t hbuf[RDMANY_LINK_FRAME];
};

struct lstripe_head {
	const uint8_t *data;
	uint32_t len;
	uint32_t fseq, stag, frames;
	uint16_t kind;
	int have;
	int noseq;                      /* stage R2, handed out at once whatever the order: 1, a frame outside the sequence
					 * (TBW_F_NOSEQ); 2, a checked unit behind the sequence (sent again, taken
					 * before), which the backend lets pass and acknowledges at once */
};

/* Which lanes data goes on, of those the peer has heard (RDMANY_LANES_SPREAD) */
enum {
	LSTRIPE_SPREAD_HOME,                /* the home lane only (RDMANY_LANES_SPREAD=0) */
	LSTRIPE_SPREAD_ALL,                 /* every lane: this end's rings add (or RDMANY_LANES_SPREAD=1) */
	LSTRIPE_SPREAD_CABLES,              /* each cable's first lane: this end's ring pairs do not add, its cables do */
};

/* How the lanes after a cable's first are kept toward the peer (lstripe_decide) */
enum {
	LSTRIPE_DECIDE_NONE,                /* as opened: RDMANY_LANES given */
	LSTRIPE_DECIDE_PEER,                /* this end's rings do not add: held where the peer's rings add and it holds them */
	LSTRIPE_DECIDE_SELF,                /* this end's rings add: held where the peer holds them */
};

struct lstripe {
	struct rdmany_link_end l;
	const struct rdmany_link_ops *lops;
	unsigned n;                     /* lanes open */
	struct rdmany_link_end *lane[LSTRIPE_MAX_LANES];
	uint8_t idx[LSTRIPE_MAX_LANES];     /* each lane's index in the lane list */
	uint8_t rank[LSTRIPE_MAX_LANES];    /* the rank of its cable */
	unsigned count, ncables, ntags; /* entries of the lane list; cables; ring pairs of each cable in it */
	uint8_t cable_name[RDMANY_WIRE_LW_CABLES];
	int verbose, stats;
	int spread;                     /* data on: LSTRIPE_SPREAD_* */
	uint32_t home_frames;

	/* how many lanes toward this peer */
	int rings_add;                  /* this end's rings add (RDMANY_LINK_CAP_RINGS_ADD, and not RDMANY_LINK_CAP_RATE_SHARED) */
	int decide;                     /* LSTRIPE_DECIDE_* */
	int decided;                    /* once per link */
	int said, said_plain;           /* the line that says how many lanes and why; the one for a peer with no word */
	uint32_t m_offer;               /* lanes this end holds for the peer: its word's `held`, and the only ones it sends on */
	uint32_t m_letgo;               /* lanes out of the stripe at the next receive poll (lstripe_compact) */
	uint32_t m_park;                /* of those, the lanes decided against: left open, idle, until the link closes */
	unsigned nparked;
	struct rdmany_link_end *parked[LSTRIPE_MAX_LANES];      /* the lanes let go, closed with the link (lstripe_close) */

	/* the peer's lanes, as masks over lane[] (bit i: lane[i]) */
	int peer_aware;                 /* its hello of the current session carried a lane word */
	uint32_t m_peer_held, m_peer_heard;
	uint32_t m_bad;                 /* lanes on a cable that is not the peer's: never sent on */
	uint32_t m_dup;                 /* lanes that copies of a hello go on: lane 0 and those the peer holds */
	/* the lanes as they stood when the peer departed (lstripe_peer_departed), for the closing statistics while it has not
	 * been heard again: a goodbye handled before them (during a drain under stage R2) must not make a lane that carried
	 * the session read as never held */
	int gone_valid;
	uint32_t gone_dup, gone_heard;
	unsigned gone_nd;               /* the data lanes then (nd) */
	uint8_t data[LSTRIPE_MAX_LANES];    /* lanes data may go on, the home lane first */
	unsigned nd;
	unsigned cable_said;            /* cables already reported as not the peer's (bits) */

	/* this end's last hello, for copies */
	uint8_t hello[RDMANY_WIRE_HELLO_LEN];
	int have_hello;
	uint32_t my_stag;
	int report_owed;
	unsigned probes[LSTRIPE_MAX_LANES];
	uint64_t probe_since[LSTRIPE_MAX_LANES];    /* the first probe of the lane in this session */
	uint32_t probe_said;
	uint32_t hello_owed;            /* lanes not heard yet that a hello skipped (one waited there): its copy is owed */
	/* a frame of this end standing on a lane not heard yet (lstripe_lane_clear): since when, the lane's count of frames
	 * gone then, units_out then; and the lanes already said to take nothing, in this session */
	uint64_t wait_since[LSTRIPE_MAX_LANES], wait_left[LSTRIPE_MAX_LANES], wait_units[LSTRIPE_MAX_LANES];
	uint32_t wedge_said;
	uint64_t wedge_ns;              /* LSTRIPE_WEDGE_NS; the tests' RDMANY_TEST_WEDGE_MS shortens it */
	uint64_t probe_due, probe_gap;
	uint64_t probe_first, probe_last;       /* LSTRIPE_PROBE_FIRST_NS, LSTRIPE_PROBE_LAST_NS (the suite's RDMANY_TEST_TBS_PROBE_MS
						 * scales both) */
	uint32_t unheard_said;          /* lanes said, in this session, to be still unheard after LSTRIPE_PROBE_SAY probes */
	uint32_t house_polls;

	/* transmit */
	unsigned tx_next;               /* the place in data[] the next unit is offered first, under a backlog */
	unsigned ctl_next;              /* the same for single frames */
	int tx_cur;                     /* the lane of the burst under construction, or -1 */
	uint64_t tx_raw_left;           /* raw bytes the last burst announced and that have not left yet */
	unsigned tx_pin;                /* their lane */
	size_t unit, split_min;         /* bytes of a burst in a round; least bytes per lane for a store to be spread */
	size_t plan_left;               /* bytes of the planned store not sent yet; 0: no plan */
	unsigned plan_n;                /* data lanes when it was planned */
	unsigned plan_pos;              /* bursts sent in the present round */
	unsigned plan_tail;             /* bursts of the last, shared round still to send; 0: in the full rounds */
	size_t plan_cap;                /* their size */
	uint32_t tx_seq;                /* the fseq after the last unit sent ... */
	int tx_seq_known;               /* ... once one was sent */
	uint32_t peer_ack;              /* the highest acknowledgement of the peer's seen (frames of ours it took) */
	int ack_known;

	/* receive */
	struct lstripe_head head[LSTRIPE_MAX_LANES];
	uint32_t skip[LSTRIPE_MAX_LANES];   /* frames of a dropped unit still to come on the lane */
	uint32_t skip_burst[LSTRIPE_MAX_LANES], skip_raw[LSTRIPE_MAX_LANES];   /* their bytes (lstripe_rest) */
	uint8_t joined[LSTRIPE_MAX_LANES];  /* the lane has carried the current session */
	int synced;
	uint32_t stag, expect;          /* the session followed, the fseq of its next unit */
	unsigned rx_cur;
	uint32_t rx_left;               /* frames of the unit being handed out still to come, on lane rx_cur */
	uint32_t rx_burst, rx_raw;      /* their bytes (lstripe_rest) */
	uint32_t gap_polls;
	uint64_t gap_since, gap_ns;
	/* which lanes an empty call polls (RDMANY_LANES_POLL), frames copied out ahead of their turn (RDMANY_LANES_AHEAD) */
	unsigned poll_every;            /* 0: every lane at every call, the lane of the last unit twice */
	uint32_t poll_n;                /* calls that left the quiet lanes out since the last that polled them */
	uint64_t units_out;             /* units handed out */
	uint64_t last_unit[LSTRIPE_MAX_LANES];      /* units_out after the lane's last one */
	unsigned ahead;
	struct lstripe_store *store[LSTRIPE_MAX_LANES]; /* made at the lane's first copy */

	uint64_t st_tx_units[LSTRIPE_MAX_LANES], st_tx_frames[LSTRIPE_MAX_LANES];
	uint64_t st_rx_units[LSTRIPE_MAX_LANES], st_rx_frames[LSTRIPE_MAX_LANES];
	uint64_t st_probes[LSTRIPE_MAX_LANES];
	uint64_t st_probes_held[LSTRIPE_MAX_LANES];      /* looks at a probe lane that found the last copy still in the link */
	uint64_t st_stale, st_stray, st_resync, st_waits, st_early, st_reports, st_skipped, st_owed, st_home, st_spread;
	/* the peer's closing hello (it withdraws a receive area one of its hellos of the session gave: its close) copied on a
	 * later lane already heard, and the reports it raised (lstripe_fill) */
	int peer_area;                  /* a hello of the peer in this session gave a receive area */
	uint64_t st_closing, st_closing_reports;
	uint32_t st_unheard_max;        /* the most frames of this end seen waiting on one lane the peer has not heard (tx_state) */
	uint64_t st_ahead, st_quiet;    /* frames copied out ahead of their turn; polls of quiet lanes left out */
	uint64_t st_letgo;              /* lanes let go (lstripe_decide) */
	uint64_t st_damaged, st_rewinds;        /* stage R2: frames the lanes reported damaged; rewinds asked */
	uint64_t st_rewound;                    /* units dropped on the home lane while what was sent again came */
	int rewinding;                          /* since a rewind, no unit taken from the home lane yet (lstripe_rx_rewind) */
	int r2_mine, r2_peer;                   /* this end's last hello, the peer's, announced stage R2 (RDMANY_WIRE_F_RESEND) */
	int gap_said;                           /* the missing unit was reported lost (stage R2), and is not here yet */
	uint64_t st_gaps;                       /* units reported lost so */
	uint64_t st_behind;                     /* units behind the sequence handed out (noseq 2) */
	uint64_t dbg_idle_since;                /* RDMANY_DEBUG: nothing handed out since then */
	uint64_t unit_wait;                     /* stage R2: the rest of the unit being handed out has not come since then */
	uint64_t st_cut;                        /* frames of a unit given up on so (stage R2) */
	size_t want_min;                        /* a unit sent again: the next space must hold this much, on the home lane
						 * (tx_want); 0: any */
};

static uint64_t lstripe_now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Is this frame the first of a unit? Then *h is its header and *frames the unit's frames, raw ones included. */
static int lstripe_parse(const uint8_t *d, uint32_t len, struct rdmany_wire_bhdr *h, uint32_t *frames)
{
	if (len < sizeof(*h))
		return 0;
	memcpy(h, d, sizeof(*h));
	if (h->magic != RDMANY_WIRE_MAGIC || h->len < sizeof(*h) || h->len > RDMANY_LINK_BURST_MAX || (h->len & 15))
		return 0;
	if (len != (h->len > RDMANY_LINK_FRAME ? RDMANY_LINK_FRAME : h->len))
		return 0;
	uint64_t f = (h->len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;
	if (h->kind == TBK_OPS && (h->flags & TBW_F_RAW))
		f += ((uint64_t)h->raw_len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;
	*frames = (uint32_t)f;
	return 1;
}

static int lstripe_is_hello(const uint8_t *d, uint32_t len, struct rdmany_wire_bhdr *h)
{
	uint32_t frames;
	return len == RDMANY_WIRE_HELLO_LEN && lstripe_parse(d, len, h, &frames) && h->kind == TBK_HELLO;
}

/* The features word of a hello (RDMANY_WIRE_HELLO_LEN bytes at d). */
static uint32_t lstripe_features(const void *d)
{
	struct rdmany_wire_hello m;

	memcpy(&m, (const uint8_t *)d + sizeof(struct rdmany_wire_bhdr), sizeof(m));
	return m.features;
}

/* What remains of the unit whose first frame (d, len) was just taken: the bytes of its burst, then those of the raw
 * frames it announces. With lstripe_next, the length every later frame of the unit must have: a frame of that length
 * is the unit's, application data perhaps, even if it reads as a hello (raw-hello-lookalike); a hello in its place
 * is one only when its length differs. */
static void lstripe_rest(const uint8_t *d, uint32_t len, uint32_t *burst, uint32_t *raw)
{
	struct rdmany_wire_bhdr h;
	uint32_t frames;

	*burst = *raw = 0;
	if (!lstripe_parse(d, len, &h, &frames))
		return;
	*burst = h.len - len;
	if (h.kind == TBK_OPS && (h.flags & TBW_F_RAW))
		*raw = h.raw_len;
}

static uint32_t lstripe_next(uint32_t *burst, uint32_t *raw)
{
	uint32_t *b = *burst ? burst : raw, n = *b > RDMANY_LINK_FRAME ? RDMANY_LINK_FRAME : *b;

	*b -= n;
	return n;
}

static const char *lstripe_name(const struct lstripe *z, unsigned i)
{
	return z->lane[i] ? z->lane[i]->spec : "?";
}

static unsigned lstripe_bits(uint32_t m)
{
	return (unsigned)__builtin_popcount(m);
}

/* "one", "two", ...; and "one lane", "two lanes", ...: for the lines that say how many lanes a link holds */
static const char *lstripe_num(char *buf, size_t len, unsigned n)
{
	static const char *const word[] = { "no", "one", "two", "three", "four", "five", "six", "seven", "eight" };

	if (n < sizeof(word) / sizeof(word[0]))
		snprintf(buf, len, "%s", word[n]);
	else
		snprintf(buf, len, "%u", n);
	return buf;
}

static const char *lstripe_lanes(char *buf, size_t len, unsigned n)
{
	char w[16];

	snprintf(buf, len, "%s lane%s", lstripe_num(w, sizeof(w), n), n == 1 ? "" : "s");
	return buf;
}

/* ---- what the two ends know of each other's lanes -------------------------------------- */

/* The lanes copies of a hello go on and the lanes data goes on, from what the peer said: lanes both ends hold. */
static void lstripe_sets(struct lstripe *z)
{
	uint32_t all = (1u << z->n) - 1, data;

	if (!z->peer_aware) {
		z->m_dup = 1;
		data = 1;
	} else {
		z->m_dup = 1u | (z->m_peer_held & z->m_offer & ~z->m_bad & all);
		data = 1u;
		if (z->spread == LSTRIPE_SPREAD_ALL)
			data |= z->m_dup & z->m_peer_heard;
		else if (z->spread == LSTRIPE_SPREAD_CABLES)
			for (unsigned i = 1; i < z->n; i++)
				if (z->idx[i] % z->ntags == 0)
					data |= (1u << i) & z->m_dup & z->m_peer_heard;
	}
	z->nd = 0;
	for (unsigned i = 0; i < z->n; i++)
		if (data & (1u << i))
			z->data[z->nd++] = (uint8_t)i;
	if (z->tx_next >= z->nd)
		z->tx_next = 0;
	if (z->ctl_next >= z->nd)
		z->ctl_next = 0;
}

/* The lane word of this end now. A lane open but not offered (it may still be let go) is not said to be held. */
static uint64_t lstripe_word(const struct lstripe *z)
{
	uint32_t held = 0, heard = 0;

	for (unsigned i = 0; i < z->n; i++) {
		if (z->idx[i] >= 8 || !(z->m_offer & (1u << i)))
			continue;
		held |= 1u << z->idx[i];
		if (z->synced && z->joined[i])
			heard |= 1u << z->idx[i];
	}
	uint64_t w = RDMANY_WIRE_LW_MAKE(held, heard, z->count, z->synced ? rdmany_wire_lw_fold(z->stag) : 0);
	for (unsigned c = 0; c < RDMANY_WIRE_LW_CABLES && c < z->ncables; c++)
		w |= (uint64_t)z->cable_name[c] << (32 + 8 * c);
	return w;
}

/* A copy of the hello in `src` with this end's lane word, into `dst` (RDMANY_WIRE_HELLO_LEN bytes). */
static void lstripe_stamp(const struct lstripe *z, uint8_t *dst, const uint8_t *src)
{
	struct rdmany_wire_hello m;

	memcpy(dst, src, RDMANY_WIRE_HELLO_LEN);
	memcpy(&m, dst + sizeof(struct rdmany_wire_bhdr), sizeof(m));
	m.features |= RDMANY_WIRE_F_LANES | (z->rings_add ? RDMANY_WIRE_F_RINGS_ADD : 0);
	m.lanes = lstripe_word(z);
	memcpy(dst + sizeof(struct rdmany_wire_bhdr), &m, sizeof(m));
}

#ifdef RDMANY_TESTING
/* Tests (RDMANY_TEST_TBS_LETGO_CLOSE=1, the suite's build only): a lane let go is closed at the next receive poll,
 * under the backend's lock, as before; the suite's scenario of a slow close (stripe-letgo-slow-close) must fail with it */
static int lstripe_test_letgo_close(void)
{
	static int v = -1;
	int x = __atomic_load_n(&v, __ATOMIC_RELAXED);

	if (x < 0) {
		const char *e = getenv("RDMANY_TEST_TBS_LETGO_CLOSE");

		x = e && *e && atoi(e) ? 1 : 0;
		__atomic_store_n(&v, x, __ATOMIC_RELAXED);
	}
	return x;
}
#endif

/* The lanes after a cable's first, decided once per link from the peer's word (the file's head: "How many lanes
 * toward this peer"). `held`: the lanes of this end the peer holds (bits over lane[]); `final`: the word was written
 * after the peer had read this end's (it follows this end's session and has heard it), so an end whose rings do not
 * add has decided by then. An end whose rings do not add decides at the first word: its own choice depends on the
 * peer's `held` only where the peer's rings add, and such a peer holds every lane it opened from the start. */
static void lstripe_decide(struct lstripe *z, const struct rdmany_wire_hello *m, uint32_t held, int final)
{
	uint32_t later = 0, keep, go, fresh;
	int peer_add = (m->features & RDMANY_WIRE_F_RINGS_ADD) != 0;
	char a[24], b[24];

	if (z->decided || z->decide == LSTRIPE_DECIDE_NONE || (z->decide == LSTRIPE_DECIDE_SELF && !final))
		return;
	for (unsigned i = 0; i < z->n; i++)
		if (z->idx[i] % z->ntags)
			later |= 1u << i;
	keep = z->decide == LSTRIPE_DECIDE_SELF || peer_add ? later & held : 0;
	go = later & ~keep;
	/* nobody sends on a lane before both ends hold it, so a lane let go has carried nothing; one that has (which the
	 * rules exclude) is kept, as its frames would be lost with it */
	for (unsigned i = 0; i < z->n; i++) {
		if (!(go & (1u << i)))
			continue;
		if (z->st_tx_frames[i] || z->st_rx_frames[i] || z->head[i].have || z->skip[i] || z->tx_cur == (int)i ||
		    (z->tx_raw_left && z->tx_pin == i) || (z->store[i] && z->store[i]->n)) {
			go &= ~(1u << i);
			fprintf(stderr, "rdmany: stripe %s: lane %s has carried frames before the two ends agreed on it: kept\n",
				z->l.spec, lstripe_name(z, i));
		}
	}
	fresh = keep & ~z->m_offer;
	z->decided = 1;
	z->m_offer = (z->m_offer | keep) & ~go;
	z->m_letgo |= go;
	/* left open until the link closes: not closed on the message path (the file's head) */
#ifdef RDMANY_TESTING
	if (!lstripe_test_letgo_close())
#endif
	z->m_park |= go;
	if (fresh)
		z->report_owed = 1;             /* the peer learns at once that this end holds them now: it probes them */
	if (z->said)
		return;
	z->said = 1;
	lstripe_lanes(a, sizeof(a), z->n - lstripe_bits(z->m_letgo));
	lstripe_num(b, sizeof(b), lstripe_bits(held | 1u));
	if (z->decide == LSTRIPE_DECIDE_SELF)
		fprintf(stderr, keep ? "rdmany: stripe %s: %s toward this peer: this end's rings add and the peer holds %s\n" :
			"rdmany: stripe %s: %s toward this peer: the peer holds %s; this end's rings add, and its lanes the peer "
			"does not hold are let go (they carried nothing)\n", z->l.spec, a, b);
	else if (keep)
		fprintf(stderr, "rdmany: stripe %s: %s toward this peer: the peer holds %s and its rings add%s\n", z->l.spec, a, b,
			z->spread == LSTRIPE_SPREAD_ALL ? "" : z->spread == LSTRIPE_SPREAD_CABLES && z->ncables > 1 ?
			"; this end sends on each cable's first (its ring pairs do not add, its cables do)" :
			"; this end sends on the first (its own rings do not add)");
	else if (peer_add)
		fprintf(stderr, "rdmany: stripe %s: %s toward this peer: the peer's rings add but it holds %s; the others are "
			"let go (they carried nothing)\n", z->l.spec, a, b);
	else
		fprintf(stderr, "rdmany: stripe %s: %s toward this peer: the peer's rings do not add, nor do this end's; %s let go "
			"(%s nothing)\n", z->l.spec, a, lstripe_bits(go) == 1 ? "the second is" : "the others are",
			lstripe_bits(go) == 1 ? "it carried" : "they carried");
}

/* A hello of the session followed (the frame at d): what it says of the peer's lanes. Masks only grow within
 * a session (a copy that comes late carries an older word). */
static void lstripe_take_word(struct lstripe *z, const uint8_t *d)
{
	struct rdmany_wire_hello m;

	memcpy(&m, d + sizeof(struct rdmany_wire_bhdr), sizeof(m));
	if (!(m.features & RDMANY_WIRE_F_LANES) || RDMANY_WIRE_LW_VERSION(m.lanes) != 1) {
		if (z->peer_aware && z->verbose)
			fprintf(stderr, "rdmany: stripe %s: the peer's hello carries no lane word any more: lane 0 only\n",
				z->l.spec);
		if (!z->decided && !z->said_plain && z->n > 1) {
			char a[24];

			z->said_plain = 1;
			fprintf(stderr, "rdmany: stripe %s: %s held toward this peer, one used: its hello carries no lane word (a "
				"plain link at one lane): everything goes on the first, the others are only "
				"listened on\n", z->l.spec, lstripe_lanes(a, sizeof(a), z->n));
		}
		z->peer_aware = 0;
		z->gone_valid = 0;              /* heard again, at one lane */
		lstripe_sets(z);
		return;
	}
	uint32_t pheld = RDMANY_WIRE_LW_HELD(m.lanes), pheard = RDMANY_WIRE_LW_HEARD(m.lanes), pcount = RDMANY_WIRE_LW_COUNT(m.lanes);
	int ours = z->have_hello && RDMANY_WIRE_LW_FOLLOWED(m.lanes) == rdmany_wire_lw_fold(z->my_stag);
	uint32_t held = 0, heard = 0;

	for (unsigned i = 0; i < z->n; i++) {
		unsigned x = z->idx[i];
		if (x >= pcount || x >= 8)
			continue;
		if (pheld & (1u << x))
			held |= 1u << i;
		if (ours && (pheard & (1u << x)))
			heard |= 1u << i;
	}
	if (z->ncables > 1) {
		/* several cables: the peer's cable of each rank whose lanes it holds must be ours of that rank */
		for (unsigned i = 0; i < z->n; i++) {
			unsigned c = z->rank[i];
			if (!(held & (1u << i)))
				continue;
			int bad = c >= RDMANY_WIRE_LW_CABLES || RDMANY_WIRE_LW_CABLE(m.lanes, c) != z->cable_name[c];
			if (!bad)
				continue;
			z->m_bad |= 1u << i;
			if (!(z->cable_said & (1u << c))) {
				z->cable_said |= 1u << c;
				if (c >= RDMANY_WIRE_LW_CABLES)
					fprintf(stderr, "rdmany: stripe %s: cable of rank %u: the lane word names %u cables at most: "
						"nothing goes on it\n", z->l.spec, c, RDMANY_WIRE_LW_CABLES);
				else
					fprintf(stderr, "rdmany: stripe %s: lane %s: its cable is named %u here and %u by the peer: it "
						"goes to another host, or the two ends order their cables differently; nothing goes "
						"on it\n", z->l.spec, lstripe_name(z, i), z->cable_name[c], RDMANY_WIRE_LW_CABLE(m.lanes, c));
			}
		}
	}
	lstripe_decide(z, &m, held, ours && pheard);
	uint32_t was_dup = z->m_dup;
	if (!z->peer_aware && z->verbose)
		fprintf(stderr, "rdmany: stripe %s: the peer holds lanes 0x%02x of %u%s and has heard this end on 0x%02x\n",
			z->l.spec, pheld, pcount, m.features & RDMANY_WIRE_F_RINGS_ADD ? ", its rings add," : "", ours ? pheard : 0);
	z->peer_aware = 1;
	z->gone_valid = 0;
	z->m_peer_held |= held;
	z->m_peer_heard |= heard;
	z->hello_owed &= ~z->m_peer_heard;
	lstripe_sets(z);
	if (z->m_dup & ~was_dup) {
		/* lanes the peer holds that this end had not sent on: probe them now */
		z->probe_gap = z->probe_first;
		z->probe_due = 0;
	}
}

static void lstripe_peer_reset(struct lstripe *z);

/* The backend's peer has departed (link.h, peer_departed): its goodbye, or taken for lost. Nothing is known of it
 * any more: no probes, no reports, hellos on lane 0 alone, until its hello (or its next process's) is heard. */
static void lstripe_peer_departed(struct rdmany_link_end *l)
{
	struct lstripe *z = (struct lstripe *)l;

	if (z->peer_aware && z->verbose)
		fprintf(stderr, "rdmany: stripe %s: the peer has departed: nothing of this driver's own goes toward it until it "
			"is heard again\n", z->l.spec);
	if (z->peer_aware) {
		z->gone_valid = 1;
		z->gone_dup = z->m_dup;
		z->gone_heard = z->m_peer_heard;
		z->gone_nd = z->nd;
	}
	lstripe_peer_reset(z);
}

/* The peer of a new session: nothing known of its lanes but lane 0. */
static void lstripe_peer_reset(struct lstripe *z)
{
	z->peer_aware = 0;
	z->m_peer_held = 1;
	z->m_peer_heard = 1;
	z->ack_known = 0;
	z->probe_said = 0;
	z->hello_owed = 0;
	memset(z->probes, 0, sizeof(z->probes));
	memset(z->probe_since, 0, sizeof(z->probe_since));
	memset(z->wait_since, 0, sizeof(z->wait_since));
	z->wedge_said = 0;
	z->unheard_said = 0;
	z->report_owed = 0;
	z->peer_area = 0;
	lstripe_sets(z);
}

/* Lane i answered -ENOLINK (link.h): it is given up without having ever carried a frame either way (on Linux, a lane
 * whose previous owner's frames never left: tb_link_linux.c, tbx_rc_pending). A lane after the first is let go at the
 * next receive poll (lstripe_compact), with one line, and the link goes on with the others, as when such a lane could not
 * be opened at all; the home lane, lane 0, is the link's own: its error is the link's. 1 when the lane is let go. */
static int lstripe_never_had(struct lstripe *z, unsigned i)
{
	if (!i)
		return 0;
	if (!(z->m_letgo & (1u << i)))
		fprintf(stderr, "rdmany: stripe %s: lane %s never had its ring pair and is given up (its previous owner's frames "
			"did not leave): the link goes on without it\n", z->l.spec, lstripe_name(z, i));
	z->m_letgo |= 1u << i;
	return 1;
}

/* Send a copy of this end's last hello, with the word of now, on lane i. 0, -EAGAIN, or the lane's error. */
static int lstripe_copy(struct lstripe *z, unsigned i)
{
	uint8_t buf[RDMANY_WIRE_HELLO_LEN];
	struct rdmany_wire_bhdr h;

	if (z->tx_raw_left && z->tx_pin == i)
		return -EAGAIN;                 /* raw frames follow their burst there */
	memcpy(&h, z->hello, sizeof(h));
	if ((uint32_t)(z->tx_seq - h.fseq) > LSTRIPE_FAR_BEHIND)
		return -EAGAIN;                 /* too old to be taken for behind the sequence */
	lstripe_stamp(z, buf, z->hello);
	int rc = z->lops->tx_ctl(z->lane[i], buf, RDMANY_WIRE_HELLO_LEN);
	if (rc == 0)
		z->st_tx_frames[i]++;
	return rc;
}

/* Whether nothing of this end waits on lane i (the lane's tx_state); 1 too where the lane cannot tell. A lane the peer
 * has not heard this end on takes one frame at a time (lstripe_house, lstripe_tx_ctl). */
static int lstripe_lane_clear(const struct lstripe *z, unsigned i)
{
	uint64_t left;
	uint32_t pending;

	if (!z->lops->tx_state || z->lops->tx_state(z->lane[i], &left, &pending))
		return 1;
	return pending == 0;
}

/* lstripe_lane_clear for a probe, at most once a second (lstripe_house), and while something waits there, how long it has
 * stood: past wedge_ns (LSTRIPE_WEDGE_NS) with none of the lane's frames gone, while the peer's units kept coming on the
 * other lanes, the ring pair takes nothing (one credit sync clears a ring that only waited for the peer's credits): one
 * line per lane and session. The lane is one the peer holds and has not heard this end on, so nothing but this end's
 * one probe or hello copy waits there. */
static int lstripe_lane_watch(struct lstripe *z, unsigned i, uint64_t now)
{
	uint64_t left;
	uint32_t pending;

	if (!z->lops->tx_state || z->lops->tx_state(z->lane[i], &left, &pending))
		return 1;
	if (!pending) {
		z->wait_since[i] = 0;
		return 1;
	}
	if (!z->wait_since[i] || left != z->wait_left[i]) {
		z->wait_since[i] = now;
		z->wait_left[i] = left;
		z->wait_units[i] = z->units_out;
	} else if (!(z->wedge_said & (1u << i)) && now - z->wait_since[i] > z->wedge_ns && z->units_out != z->wait_units[i]) {
		z->wedge_said |= 1u << i;
		fprintf(stderr, "rdmany: stripe %s: lane %s: %u frame%s of this end %s stood on it for %llu ms, taken by nothing, "
			"while the peer's frames keep coming on the other lanes and it has not heard this end on this one: the "
			"ring pair takes nothing. Past one credit sync (about 13 s) this is not the peer's flow control: on an AMD "
			"host router it is a wedged ring, which does not clear by itself (the kernel log of rdmany_tb names the "
			"ring; its automatic reset, auto_reset=2, or root's recipe clears it: unbind the host interface from the "
			"thunderbolt driver, reset its PCI function, bind it again). The link goes on with the other lanes\n",
			z->l.spec, lstripe_name(z, i), pending, pending == 1 ? "" : "s", pending == 1 ? "has" : "have",
			(unsigned long long)((now - z->wait_since[i]) / 1000000ull));
	}
	return 0;
}

/* Called at each receive poll: the report owed, and the probes of the lanes the peer has not heard. A probe goes on a
 * lane only while nothing of this end waits there, as the backend's hellos toward a peer not known yet go one at a time
 * (backend_link.c, tb_tx_clear): the next once the last has left. Such a lane carries no data, so what waits there is a
 * probe or a hello its far end has not taken: a peer that holds the lane and died before hearing this end on it, or a
 * ring pair that does not send. More copies behind it would tell the peer nothing the first will not, and frames left
 * waiting toward a peer that departed are what wedges an AMD router. Before, a copy left at every turn of the schedule
 * whatever waited (os-read-amd-cap saw 7 waiting on the second lane 2.5 s after its peer died; up to 16, the Linux
 * link's slots for single frames). A lane whose far end takes nothing keeps its one copy, and is given up as before.
 * A hello that lstripe_tx_ctl did not copy onto such a lane (one waited there) is owed to it: once the lane is clear, a copy
 * of the last hello goes there at the next call, whatever the probes' schedule, so that the latest word and session
 * follow the frame that waited. Nothing goes once the peer has departed (lstripe_peer_departed) until it is heard again.
 */
static void lstripe_house(struct lstripe *z)
{
	if (!z->peer_aware || !z->have_hello)
		return;
	if (z->report_owed && lstripe_copy(z, 0) == 0) {
		z->report_owed = 0;
		z->st_reports++;
	}
	uint32_t owed = z->hello_owed & z->m_dup & ~z->m_peer_heard;
	z->hello_owed = owed;
	for (unsigned i = 1; owed && i < z->n; i++) {
		if ((owed & (1u << i)) && lstripe_lane_clear(z, i) && lstripe_copy(z, i) == 0) {
			z->hello_owed &= ~(1u << i);
			z->st_owed++;
		}
	}
	uint32_t probe = z->m_dup & ~z->m_peer_heard & ~z->probe_said;
	if (!probe || (++z->house_polls & 15))
		return;
	uint64_t now = lstripe_now();
	if (now < z->probe_due)
		return;
	if (!z->probe_gap)
		z->probe_gap = z->probe_first;
	int sent = 0, held = 0;
	for (unsigned i = 1; i < z->n; i++) {
		if (!(probe & (1u << i)))
			continue;
		if (!z->probe_since[i])
			z->probe_since[i] = now;
		if (z->probes[i] >= LSTRIPE_PROBE_MAX || now - z->probe_since[i] > LSTRIPE_PROBE_GIVEUP_NS) {
			z->probe_said |= 1u << i;
			fprintf(stderr, "rdmany: stripe %s: lane %s: the peer holds it and has not heard this end on it after %u "
				"hellos in %llu ms: it carries no data in this session (a ring pair that does not send: see the "
				"kernel log; the link goes on with the other lanes)\n", z->l.spec, lstripe_name(z, i), z->probes[i],
				(unsigned long long)((now - z->probe_since[i]) / 1000000ull));
			continue;
		}
		if (!lstripe_lane_watch(z, i, now)) {
			z->st_probes_held[i]++;
			held = 1;
			continue;               /* its last copy has not left yet: one at a time */
		}
		if (lstripe_copy(z, i) == 0) {
			z->probes[i]++;
			z->st_probes[i]++;
			sent = 1;
			/* Each of these copies left the lane (one at a time: lstripe_lane_watch), and the peer, which holds the lane,
			 * has said nothing of hearing this end there: no data of this end goes on it meanwhile. Said once per
			 * lane and session, whatever the cause: a peer that heard and whose word saying so was lost (before
			 * lstripe_fill sent its report again, often for the rest of the session; under stage R2 a damaged frame can
			 * be that word), or one whose receive side of the lane takes frames and reads none. */
			if (z->probes[i] == LSTRIPE_PROBE_SAY && !(z->unheard_said & (1u << i))) {
				z->unheard_said |= 1u << i;
				fprintf(stderr, "rdmany: stripe %s: lane %s: the peer holds it and has not said it heard this end "
					"there after %u hellos in %llu ms that left the lane: until it does, this end's data goes on "
					"the other lanes alone (%u of %u carry it)\n", z->l.spec, lstripe_name(z, i), z->probes[i],
					(unsigned long long)((now - z->probe_since[i]) / 1000000ull), z->nd, z->n);
			}
		}
	}
	/* Held back and nothing sent: looked at again at the next pass, not a whole period later. A copy that waits a
	 * moment behind another (the backend's hello, sent while the peer's end of the lane was not listening yet) must not
	 * put the lane's first probe off by 20 ms: a peer that exchanged its messages and left in that time would find it
	 * sent just before its goodbye, and leave it in the link. */
	if (held && !sent)
		return;
	z->probe_due = now + z->probe_gap;
	z->probe_gap = z->probe_gap * 2 > z->probe_last ? z->probe_last : z->probe_gap * 2;
}

/* The fseq after the unit whose header is h. */
static void lstripe_note_sent(struct lstripe *z, const struct rdmany_wire_bhdr *h)
{
	uint64_t f = (h->len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;
	if (h->kind == TBK_OPS && (h->flags & TBW_F_RAW))
		f += ((uint64_t)h->raw_len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;
	uint32_t end = h->fseq + (uint32_t)f;
	if (!z->tx_seq_known || (int32_t)(end - z->tx_seq) > 0) {
		z->tx_seq = end;
		z->tx_seq_known = 1;
	}
}

/* Is the link idle: few enough of this end's frames not yet acknowledged that a unit stays on the home lane? */
static int lstripe_idle(const struct lstripe *z)
{
	if (z->nd <= 1)
		return 1;
	if (!z->home_frames)
		return 0;
	return !z->ack_known || (int32_t)(z->tx_seq - z->peer_ack) <= (int32_t)z->home_frames;
}

/* ---- transmit ------------------------------------------------------------------------- */

static uint8_t *lstripe_tx_get(struct rdmany_link_end *l, size_t *cap)
{
	struct lstripe *z = (struct lstripe *)l;
	size_t c = 0;

	if (z->tx_cur >= 0)
		return NULL;
	if (z->tx_raw_left) {
		/* raw frames follow their burst on its lane: the receiver reads them there */
		uint8_t *b = z->lops->tx_get(z->lane[z->tx_pin], &c);
		if (!b)
			return NULL;
		z->tx_cur = (int)z->tx_pin;
		*cap = c;
		return b;
	}
	size_t want = z->nd > 1 ? LSTRIPE_UNIT_FREE : RDMANY_LINK_BURST_MAX;
	unsigned start;
	if (z->plan_left) {
		/* full bursts, one per lane, while more than two rounds of them are left; then what is left in
		 * equal shares, one burst per lane: every lane has carried the same bytes */
		size_t full = z->unit - LSTRIPE_UNIT_HDR;
		unsigned pn = z->plan_n;
		if (!z->plan_tail && z->plan_pos == 0 && z->plan_left <= 2 * pn * full) {
			z->plan_tail = pn;
			z->plan_cap = ((z->plan_left + pn - 1) / pn + LSTRIPE_UNIT_HDR + 32 + 15) & ~(size_t)15;
			if (z->plan_cap < 256)
				z->plan_cap = 256;
		}
		want = z->plan_tail ? z->plan_cap : z->unit;
		start = z->tx_next;
	} else if (lstripe_idle(z)) {
		start = 0;                      /* the home lane */
	} else {
		start = z->tx_next;
	}
	if (z->want_min > want)
		want = z->want_min;             /* a unit sent again (stage R2): it cannot be cut, and goes on the home lane */
	for (unsigned k = 0; k < (z->want_min ? 1u : z->nd); k++) {
		unsigned i = z->data[(start + k) % z->nd];
		if (z->want_min)
			i = z->data[0];
		if (z->want_min && z->lops->tx_want)
			z->lops->tx_want(z->lane[i], z->want_min);
		uint8_t *b = z->lops->tx_get(z->lane[i], &c);
		if (!b)
			continue;
		if (c < z->want_min) {
			z->lops->tx_put(z->lane[i], b, 0);
			continue;
		}
		z->tx_cur = (int)i;
		z->want_min = 0;
		*cap = c < want ? c : want;
		return b;
	}
	return NULL;
}

static int lstripe_tx_put(struct rdmany_link_end *l, uint8_t *burst, size_t len)
{
	struct lstripe *z = (struct lstripe *)l;
	struct rdmany_wire_bhdr h = { 0 };

	if (z->tx_cur < 0)
		return -EIO;
	unsigned i = (unsigned)z->tx_cur;
	int raw_piece = z->tx_raw_left != 0;
	if (len >= sizeof(h) && !raw_piece)
		memcpy(&h, burst, sizeof(h));           /* read now: once sent the space is the lane's again */
	int rc = z->lops->tx_put(z->lane[i], burst, len);
	if (rc)
		return rc;                              /* -EAGAIN: the space stays valid, on that lane */
	z->tx_cur = -1;
	if (!len)
		return 0;
	z->st_tx_frames[i] += (len + RDMANY_LINK_FRAME - 1) / RDMANY_LINK_FRAME;
	if (raw_piece) {
		z->tx_raw_left -= len < z->tx_raw_left ? len : z->tx_raw_left;
		return 0;
	}
	z->st_tx_units[i]++;
	if (h.magic == RDMANY_WIRE_MAGIC) {
		lstripe_note_sent(z, &h);
		if (h.kind == TBK_OPS && (h.flags & TBW_F_RAW) && h.raw_len) {
			z->tx_raw_left = h.raw_len;
			z->tx_pin = i;
		}
	}
	if (z->plan_left) {
		size_t carried = len > LSTRIPE_UNIT_HDR ? len - LSTRIPE_UNIT_HDR : 0;
		z->plan_left -= carried < z->plan_left ? carried : z->plan_left;
		if (z->plan_tail) {
			if (--z->plan_tail == 0)
				z->plan_left = 0;
		} else {
			z->plan_pos = (z->plan_pos + 1) % z->plan_n;
		}
	}
	/* the next unit under a backlog, or of a plan, starts on the data lane after this one */
	for (unsigned k = 0; k < z->nd; k++)
		if (z->data[k] == i) {
			z->tx_next = (k + 1) % z->nd;
			break;
		}
	if (i == 0)
		z->st_home++;
	else
		z->st_spread++;
	return 0;
}

static int lstripe_tx_ctl(struct rdmany_link_end *l, const void *data, size_t len)
{
	struct lstripe *z = (struct lstripe *)l;
	struct rdmany_wire_bhdr h;
	uint8_t buf[RDMANY_WIRE_HELLO_LEN];

	if (z->tx_raw_left)
		return -EAGAIN;                         /* the receiver takes what comes now on that lane for raw data */
	int hello = len <= RDMANY_LINK_FRAME && lstripe_is_hello(data, (uint32_t)len, &h);
	if (z->want_min && !hello) {
		/* a unit of one frame sent again (stage R2: tx_want): on the home lane, behind what went there before
		 * (lstripe_rx_rewind at the peer) */
		int rc = z->lops->tx_ctl(z->lane[z->data[0]], data, len);
		if (rc == 0) {
			z->want_min = 0;
			z->st_tx_units[z->data[0]]++;
			z->st_tx_frames[z->data[0]]++;
			if (len >= sizeof(h)) {
				memcpy(&h, data, sizeof(h));
				if (h.magic == RDMANY_WIRE_MAGIC && !(h.flags & TBW_F_NOSEQ))
					lstripe_note_sent(z, &h);
			}
		}
		return rc;
	}
	if (hello || (len <= RDMANY_LINK_FRAME && z->l.keep_frame_us && len <= RDMANY_WIRE_HELLO_LEN)) {
		/* a hello on lane 0 and on every lane the peer holds: whichever of those lanes the peer listens on,
		 * it learns this end and its sequence. And every single frame on those lanes when the lanes doze
		 * without frames (keep_frame_us): the backend's frame per period then reaches each ring. The
		 * receiver hands out the first copy and drops the others as behind the sequence */
		const void *out = data;
		if (hello) {
			z->r2_mine = (lstripe_features(data) & RDMANY_WIRE_F_RESEND) != 0;
			lstripe_stamp(z, buf, data);
			out = buf;
		}
		int sent = 0, sent0 = 0;
		for (unsigned i = 0; i < z->n; i++) {
			if (!(z->m_dup & (1u << i)))
				continue;
			if (i && !(z->m_peer_heard & (1u << i)) && !lstripe_lane_clear(z, i)) {
				/* a lane the peer has not heard this end on, where a frame of this end still waits: one at a
				 * time (lstripe_house). A hello skipped there is owed: its last copy follows once the lane is clear */
				if (hello) {
					z->hello_owed |= 1u << i;
					z->st_skipped++;
				}
				continue;
			}
			int rc = z->lops->tx_ctl(z->lane[i], out, len);
			if (rc == 0) {
				sent++;
				sent0 |= i == 0;
				z->st_tx_frames[i]++;
			} else if (rc != -EAGAIN && !(rc == -ENOLINK && lstripe_never_had(z, i))) {
				return rc;
			}
		}
		if (!sent)
			return -EAGAIN;
		if (hello) {
			lstripe_note_sent(z, &h);
			memcpy(z->hello, data, RDMANY_WIRE_HELLO_LEN);   /* the hello that left, kept for the copies */
			z->have_hello = 1;
			z->my_stag = h.stag;
			if (sent0)
				z->report_owed = 0;             /* it carried the word of now on lane 0 */
		} else if (len >= sizeof(h)) {
			memcpy(&h, data, sizeof(h));
			if (h.magic == RDMANY_WIRE_MAGIC && !(h.flags & TBW_F_NOSEQ))
				lstripe_note_sent(z, &h);   /* (a frame outside the sequence counts nothing) */
		}
		return 0;
	}
	/* any other single frame on one data lane: the home lane while the link is idle, else the lanes in turn
	 * (a whole frame sent only to keep the path warm is one of these: its bytes are spread over the lanes) */
	unsigned start = lstripe_idle(z) ? 0 : z->ctl_next;
	for (unsigned k = 0; k < z->nd; k++) {
		unsigned i = z->data[(start + k) % z->nd];
		int rc = z->lops->tx_ctl(z->lane[i], data, len);
		if (rc == -EAGAIN || (rc == -ENOLINK && lstripe_never_had(z, i)))
			continue;
		if (rc == 0) {
			z->st_tx_units[i]++;
			z->st_tx_frames[i]++;
			z->ctl_next = ((start + k) % z->nd + 1) % z->nd;
			if (len >= sizeof(h)) {
				memcpy(&h, data, sizeof(h));
				if (h.magic == RDMANY_WIRE_MAGIC && !(h.flags & TBW_F_NOSEQ))
					lstripe_note_sent(z, &h);
			}
		}
		return rc;
	}
	return -EAGAIN;
}

/* A store of `bytes` is coming: the bursts offered from now on give every data lane the same share of it (tx_get). */
static void lstripe_tx_plan(struct rdmany_link_end *l, size_t bytes)
{
	struct lstripe *z = (struct lstripe *)l;

	z->plan_pos = 0;
	z->plan_tail = 0;
	z->plan_n = z->nd;
	z->plan_left = z->nd > 1 && bytes / z->nd >= z->split_min ? bytes : 0;  /* a short store goes whole on one lane */
}

/* ---- receive -------------------------------------------------------------------------- */

static void lstripe_drop(struct lstripe *z, unsigned i, const uint8_t *d, uint32_t len, uint32_t frames, uint64_t *count)
{
	z->skip[i] = frames - 1;
	lstripe_rest(d, len, &z->skip_burst[i], &z->skip_raw[i]);
	(*count)++;
}

/* A frame of the session followed has come on lane i (its header h). */
static void lstripe_heard(struct lstripe *z, unsigned i, const struct rdmany_wire_bhdr *h)
{
	if (!z->joined[i]) {
		z->joined[i] = 1;
		if (i)
			z->report_owed = 1;     /* the peer learns it at the next poll */
	}
	if (!z->ack_known || (int32_t)(h->ack - z->peer_ack) > 0) {
		z->peer_ack = h->ack;
		z->ack_known = 1;
	}
}

/* The sequence starts (again) at the hello in head[i]. */
static void lstripe_sync(struct lstripe *z, unsigned i)
{
	if (z->verbose)
		fprintf(stderr, "rdmany: stripe %s: %s session %08x at frame %u, seen on lane %s\n", z->l.spec,
			!z->synced ? "following" : z->head[i].stag != z->stag ? "the peer started again:" : "a jump in the sequence of",
			z->head[i].stag, z->head[i].fseq, z->lane[i]->spec);
	int other = !z->synced || z->head[i].stag != z->stag;
	z->synced = 1;
	z->stag = z->head[i].stag;
	z->expect = z->head[i].fseq;
	memset(z->joined, 0, sizeof(z->joined));
	z->joined[i] = 1;
	z->st_resync++;
	if (other)
		lstripe_peer_reset(z);
	if (z->head[i].kind == TBK_HELLO && z->head[i].len == RDMANY_WIRE_HELLO_LEN) {
		lstripe_take_word(z, z->head[i].data);
		/* the hello that starts the sequence says whether the peer runs stage R2 as well as its copies do: it
		 * may be the only one this driver sees (its copies on the other lanes waited there, and are dropped
		 * below), and without it a lost unit was waited for until the link was given up (the Macs, one lane) */
		z->r2_peer = (lstripe_features(z->head[i].data) & RDMANY_WIRE_F_RESEND) != 0;
	}
	/* what waits on the other lanes was sent before this hello */
	for (unsigned k = 0; k < z->n; k++) {
		if (k == i || !z->head[k].have)
			continue;
		z->head[k].have = 0;
		lstripe_drop(z, k, z->head[k].data, z->head[k].len, z->head[k].frames, &z->st_stale);
	}
}

/* The next frame of lane i, as the lower driver's rx_next: those copied out ahead of their turn first (lstripe_ahead), then
 * the lane's own. A frame given from the copy stays as it is until the next call into this driver: the copy is
 * written only by lstripe_ahead, at a call that hands the backend nothing, and the lane's head is moved out of it first. */
static int lstripe_lane_rx(struct lstripe *z, unsigned i, const uint8_t **d, uint32_t *len)
{
	struct lstripe_store *s = z->store[i];

	if (s && s->n) {
		*d = s->buf + (size_t)s->first * RDMANY_LINK_FRAME;
		*len = s->len[s->first];
		s->first = (s->first + 1) % s->cap;
		s->n--;
		return *len ? 1 : -EBADMSG;
	}
	return z->lops->rx_next(z->lane[i], d, len);
}

/* Lane i holds the first frame of a unit later than the one awaited, which is on no lane yet: the frames behind that
 * one are copied out of the lane, up to `ahead` of them (RDMANY_LANES_AHEAD). Taking them gives the lane's receive
 * descriptors back to its controller, and with end-to-end flow control the sender's credits: the lane's sender goes
 * on while another lane's unit is awaited, instead of stopping once the ring is full. The head is copied first: a
 * frame taken behind it lets the controller reuse its slot. 0, or the lane's error. */
static int lstripe_ahead(struct lstripe *z, unsigned i)
{
	struct lstripe_store *s = z->store[i];
	struct lstripe_head *hd = &z->head[i];

	if (!s) {
		s = calloc(1, sizeof(*s));
		if (s) {
			s->len = calloc(z->ahead, sizeof(*s->len));
			s->buf = malloc((size_t)z->ahead * RDMANY_LINK_FRAME);
		}
		if (!s || !s->len || !s->buf) {
			if (s) {
				free(s->len);
				free(s->buf);
				free(s);
			}
			fprintf(stderr, "rdmany: stripe %s: no memory for %u frames copied out ahead of their turn: no more are "
				"(what other lanes hold is handed out)\n", z->l.spec, z->ahead);
			z->ahead = 0;
			return 0;
		}
		s->cap = z->ahead;
		z->store[i] = s;
	}
	if (s->n >= s->cap)
		return 0;
	if (hd->data != s->hbuf) {
		memcpy(s->hbuf, hd->data, hd->len);
		hd->data = s->hbuf;
	}
	while (s->n < s->cap) {
		const uint8_t *d;
		uint32_t len;
		int rc = z->lops->rx_next(z->lane[i], &d, &len);

		if (rc == -EBADMSG)
			len = 0;                /* a damaged frame keeps its place in the lane's order (stage R2) */
		else if (rc <= 0)
			return rc;
		uint32_t at = (s->first + s->n) % s->cap;
		if (len)
			memcpy(s->buf + (size_t)at * RDMANY_LINK_FRAME, d, len);
		s->len[at] = len;
		s->n++;
		z->st_ahead++;
	}
	return 0;
}

#ifdef RDMANY_TESTING
/* Tests (RDMANY_TEST_TBS_REPORT_R1=1, the suite's build only): a hello on a later lane already heard asks for the report
 * again under stage R1 as well, the earlier rule; the suite's scenario of the peer's closing hello
 * (stripe-closing-hello-r1) must fail with it */
static int lstripe_test_report_r1(void)
{
	static int v = -1;
	int x = __atomic_load_n(&v, __ATOMIC_RELAXED);

	if (x < 0) {
		const char *e = getenv("RDMANY_TEST_TBS_REPORT_R1");

		x = e && *e && atoi(e) ? 1 : 0;
		__atomic_store_n(&v, x, __ATOMIC_RELAXED);
	}
	return x;
}

/* Tests (RDMANY_TEST_TBS_NO_REPORT_AGAIN=1, the suite's build only): a probe on a later lane already heard asks for no
 * report again (lstripe_fill), as before; the suite's scenario of a lost report (stripe-report-lost) must fail with it */
static int lstripe_test_no_report_again(void)
{
	static int v = -1;
	int x = __atomic_load_n(&v, __ATOMIC_RELAXED);

	if (x < 0) {
		const char *e = getenv("RDMANY_TEST_TBS_NO_REPORT_AGAIN");

		x = e && *e && atoi(e) ? 1 : 0;
		__atomic_store_n(&v, x, __ATOMIC_RELAXED);
	}
	return x;
}

/* Tests (RDMANY_TEST_TBS_ONE_HELLO=1, the suite's build only): the peer's hellos after the one the sequence starts
 * with tell this driver nothing of stage R2, as when they are not seen (the Macs: one lane, the hello's other copy
 * dropped at the sync, the peer established at once) */
static int lstripe_test_one_hello(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("RDMANY_TEST_TBS_ONE_HELLO");
		v = e && *e && atoi(e) != 0;
	}
	return v;
}
#endif

/* Make lane i show the first frame of its next unit that may still count. 1: head[i] is set; 0: nothing now; <0. */
static int lstripe_fill(struct lstripe *z, unsigned i)
{
	for (unsigned n = 0; n < LSTRIPE_DRAIN; n++) {
		const uint8_t *d;
		uint32_t len, frames;
		struct rdmany_wire_bhdr h;
		int rc = lstripe_lane_rx(z, i, &d, &len);

		if (rc == -EBADMSG) {
			/* a damaged frame on this lane (stage R2): in the rest of a unit dropped, one more of it; where a
			 * unit begins, its place in the order cannot be known: the backend learns of it now (it asks the
			 * peer to send again from what it lacks), and the lane's next frames that begin no unit pass as
			 * strays */
			z->st_damaged++;
			if (z->skip[i]) {
				lstripe_next(&z->skip_burst[i], &z->skip_raw[i]);
				z->skip[i]--;
				continue;
			}
			return rc;
		}
		if (rc == -ENOLINK && lstripe_never_had(z, i))
			return 0;
		if (rc <= 0)
			return rc;
		z->st_rx_frames[i]++;
		if (z->skip[i]) {
			/* the rest of a dropped unit; a hello in its place is a unit cut short by a peer that started again
			 * (not a frame of the length the unit's next frame has: lstripe_rest) */
			if (len == lstripe_next(&z->skip_burst[i], &z->skip_raw[i]) || !lstripe_is_hello(d, len, &h)) {
				z->skip[i]--;
				continue;
			}
			z->skip[i] = 0;
		}
		if (!lstripe_parse(d, len, &h, &frames)) {
			z->st_stray++;                  /* not the start of a unit: left by an earlier process */
			continue;
		}
		if (!z->synced) {
			if (h.kind != TBK_HELLO) {
				lstripe_drop(z, i, d, len, frames, &z->st_stray);
				continue;
			}
		} else if (h.stag != z->stag) {
			/* another session: newer only on a lane that already carried the current one */
			if (h.kind != TBK_HELLO || !z->joined[i]) {
				lstripe_drop(z, i, d, len, frames, &z->st_stray);
				continue;
			}
		} else {
			/*
			 * The peer's hello again on a later lane where this end has heard it already: a probe (lstripe_house), so
			 * the peer has not learned that this end heard it there. The report that said so is one copy of this
			 * end's hello on lane 0, and can be lost (a damaged frame where a unit begins, stage R2); then only the
			 * backend's next hello carried this end's word again (every 20 ms until the peer answers, then at a new
			 * session, a change of its receive area or its close), and until then the peer probed on and kept the
			 * lane out of its data: often the whole session. The report goes again (report_owed: lstripe_house, at the
			 * next poll). A copy of the backend's own hello on that lane asks one too: one more frame on lane 0, at
			 * a hello.
			 *
			 * Only under stage R2 at both ends. Under stage R1 a frame that comes damaged gives an established link
			 * up (backend_link.c, tb_rx_n), and before that the two backends' hellos go on, each carrying this end's
			 * word, until both know each other: a lost report is made good without sending it again. A report sent
			 * again under R1 would only answer a copy of the peer's hello, its closing one among them, after which
			 * nothing holds the peer (no drain at its close, tb_close): it would be a frame of this end left with
			 * its controller after the peer released its lane, on an end that may not send first (an AMD host
			 * router) what the quiet rule exists to avoid. Under stage R2 the peer's close waits until this end has
			 * acknowledged what it sent, the closing hello included.
			 */
			int hello = h.kind == TBK_HELLO && len == RDMANY_WIRE_HELLO_LEN, closing = 0;
			if (hello) {
				struct rdmany_wire_hello m;

				memcpy(&m, d + sizeof(struct rdmany_wire_bhdr), sizeof(m));
				closing = !m.area_log2 && z->peer_area;
				if (m.area_log2)
					z->peer_area = 1;
			}
			if (i && z->joined[i] && hello) {
				int r2 = z->r2_mine & z->r2_peer;
#ifdef RDMANY_TESTING
				r2 |= lstripe_test_report_r1();
				if (lstripe_test_no_report_again())
					r2 = 0;
#endif
				z->st_closing += closing;
				if (r2) {
					z->st_closing_reports += closing && !z->report_owed;
					z->report_owed = 1;
				}
			}
			lstripe_heard(z, i, &h);
			if (h.kind == TBK_HELLO && len == RDMANY_WIRE_HELLO_LEN) {
				lstripe_take_word(z, d);    /* a copy behind the sequence is read before it is dropped */
#ifdef RDMANY_TESTING
				if (!lstripe_test_one_hello())
#endif
				z->r2_peer = (lstripe_features(d) & RDMANY_WIRE_F_RESEND) != 0;
			}
			if ((h.flags & TBW_F_NOSEQ) && frames == 1) {
				/* a frame outside the sequence (stage R2): handed out at once, whatever the order */
				z->head[i] = (struct lstripe_head){ d, len, h.fseq, h.stag, frames, h.kind, 1, 1 };
				return 1;
			}
			if ((int32_t)(h.fseq - z->expect) < 0 && (h.flags & TBW_F_SUM)) {
				/* a unit sent again and taken before (stage R2): the backend is told, so that it says
				 * again how far it is (its acknowledgement may have been lost, and the peer would send
				 * this again and again); hello copies, which carry no check, are dropped below */
				z->head[i] = (struct lstripe_head){ d, len, h.fseq, h.stag, frames, h.kind, 1, 2 };
				return 1;
			}
			if (z->rewinding && h.fseq != z->expect) {
				/* in flight before what is sent again (lstripe_rx_rewind) */
				lstripe_drop(z, i, d, len, frames, &z->st_rewound);
				continue;
			}
			if ((int32_t)(h.fseq - z->expect) < 0) {
				lstripe_drop(z, i, d, len, frames, &z->st_stale);   /* behind the sequence: a hello's other copy */
				continue;
			}
		}
		z->head[i] = (struct lstripe_head){ d, len, h.fseq, h.stag, frames, h.kind, 1, 0 };
		return 1;
	}
	return 0;
}

/* A frame outside the sequence, or a unit behind it (lstripe_head, noseq), waits at the head of a lane: handed out now.
 * 1, or 0: none. */
static int lstripe_noseq_out(struct lstripe *z, const uint8_t **data, uint32_t *len)
{
	for (unsigned i = 0; i < z->n; i++) {
		struct lstripe_head *hd = &z->head[i];
		if (!hd->have || !hd->noseq)
			continue;
		if (hd->noseq == 2) {
			/* a unit behind the sequence: its later frames follow on its lane; expect stays */
			z->rx_cur = i;
			z->rx_left = hd->frames - 1;
			z->unit_wait = 0;
			lstripe_rest(hd->data, hd->len, &z->rx_burst, &z->rx_raw);
			z->st_behind++;
		}
		hd->have = 0;
		hd->noseq = 0;
		*data = hd->data;
		*len = hd->len;
		z->st_rx_units[i]++;
		z->last_unit[i] = ++z->units_out;       /* an active lane (RDMANY_LANES_POLL), as an acknowledgement in the
							 * sequence makes it under stage R1 */
		return 1;
	}
	return 0;
}

static uint32_t lstripe_remap(uint32_t m, const int *map, unsigned n)
{
	uint32_t r = 0;

	for (unsigned i = 0; i < n; i++)
		if ((m & (1u << i)) && map[i] >= 0)
			r |= 1u << map[i];
	return r;
}

/* The lanes let go leave the stripe and the others take their places, in order. Done at the head of a receive poll,
 * where no caller holds a lane's index; the lanes let go have carried nothing, so nothing of theirs is in the state
 * carried over. Those decided against (lstripe_decide) are left open, idle, and closed with the link (lstripe_close): this poll
 * holds the backend's lock on the message path, and a close may take tens of milliseconds. A lane given up
 * (lstripe_never_had) is closed here. */
static void lstripe_compact(struct lstripe *z)
{
	int map[LSTRIPE_MAX_LANES];
	unsigned n = z->n, k = 0;

	for (unsigned i = 0; i < n; i++) {
		if (z->m_letgo & (1u << i)) {
			int park = (z->m_park & (1u << i)) != 0;

			if (z->verbose && park)
				fprintf(stderr, "rdmany: stripe %s: lane %s let go: it carries nothing toward this peer (the line "
					"above says why: the two ends' rings do not add, or the peer does not hold it), and it is held "
					"open and idle until the link closes, so a list of this process's lanes still shows it. Closed "
					"here, in a receive poll under the backend's lock, it would stop the link for as long as a "
					"lane's close takes: about 85 ms on a Mac\n", z->l.spec, lstripe_name(z, i));
			else if (z->verbose)
				fprintf(stderr, "rdmany: stripe %s: lane %s let go\n", z->l.spec, lstripe_name(z, i));
			if (park)
				z->parked[z->nparked++] = z->lane[i];
			else
				z->lops->close(z->lane[i]);
			z->lane[i] = NULL;
			if (z->store[i]) {
				/* never made for a lane that carried nothing; freed all the same */
				free(z->store[i]->len);
				free(z->store[i]->buf);
				free(z->store[i]);
				z->store[i] = NULL;
			}
			z->st_letgo++;
			map[i] = -1;
			continue;
		}
		map[i] = (int)k;
		if (k != i) {
			z->lane[k] = z->lane[i];
			z->idx[k] = z->idx[i];
			z->rank[k] = z->rank[i];
			z->head[k] = z->head[i];
			z->skip[k] = z->skip[i];
			z->skip_burst[k] = z->skip_burst[i];
			z->skip_raw[k] = z->skip_raw[i];
			z->joined[k] = z->joined[i];
			z->probes[k] = z->probes[i];
			z->probe_since[k] = z->probe_since[i];
			z->wait_since[k] = z->wait_since[i];
			z->wait_left[k] = z->wait_left[i];
			z->wait_units[k] = z->wait_units[i];
			z->last_unit[k] = z->last_unit[i];
			z->store[k] = z->store[i];
			z->st_tx_units[k] = z->st_tx_units[i];
			z->st_tx_frames[k] = z->st_tx_frames[i];
			z->st_rx_units[k] = z->st_rx_units[i];
			z->st_rx_frames[k] = z->st_rx_frames[i];
			z->st_probes[k] = z->st_probes[i];
			z->st_probes_held[k] = z->st_probes_held[i];
		}
		k++;
	}
	for (unsigned i = k; i < n; i++) {
		z->lane[i] = NULL;
		z->head[i].have = 0;
		z->skip[i] = z->skip_burst[i] = z->skip_raw[i] = 0;
		z->joined[i] = 0;
		z->probes[i] = 0;
		z->probe_since[i] = 0;
		z->wait_since[i] = 0;
		z->last_unit[i] = 0;
		z->store[i] = NULL;             /* moved to its lane's new place, or freed above */
		z->st_tx_units[i] = z->st_tx_frames[i] = z->st_rx_units[i] = z->st_rx_frames[i] = z->st_probes[i] = 0;
		z->st_probes_held[i] = 0;
	}
	z->m_offer = lstripe_remap(z->m_offer, map, n);
	z->m_peer_held = lstripe_remap(z->m_peer_held, map, n);
	z->m_peer_heard = lstripe_remap(z->m_peer_heard, map, n);
	z->gone_dup = lstripe_remap(z->gone_dup, map, n);
	z->gone_heard = lstripe_remap(z->gone_heard, map, n);
	z->m_bad = lstripe_remap(z->m_bad, map, n);
	z->probe_said = lstripe_remap(z->probe_said, map, n);
	z->hello_owed = lstripe_remap(z->hello_owed, map, n);
	z->wedge_said = lstripe_remap(z->wedge_said, map, n);
	z->unheard_said = lstripe_remap(z->unheard_said, map, n);
	z->rx_cur = map[z->rx_cur] >= 0 ? (unsigned)map[z->rx_cur] : 0;
	if (z->tx_cur >= 0)
		z->tx_cur = map[z->tx_cur];
	z->tx_pin = map[z->tx_pin] >= 0 ? (unsigned)map[z->tx_pin] : 0;
	z->m_letgo = 0;
	z->m_park = 0;
	z->n = k;
	lstripe_sets(z);
}

static int lstripe_rx_next(struct rdmany_link_end *l, const uint8_t **data, uint32_t *len)
{
	struct lstripe *z = (struct lstripe *)l;
	int pick = -1, early = -1, early_hello = -1, other = -1, polled = -1, all;

	if (z->m_letgo)
		lstripe_compact(z);
	lstripe_house(z);
	if (z->rx_left) {
		/* inside a unit: its lane only */
		struct rdmany_wire_bhdr h;
		int rc = lstripe_lane_rx(z, z->rx_cur, data, len);
		if (rc == -EBADMSG) {
			/* one frame of the unit came damaged (stage R2): its place is taken, the backend is told */
			z->st_damaged++;
			z->rx_left--;
			z->unit_wait = 0;
			lstripe_next(&z->rx_burst, &z->rx_raw);
			return rc;
		}
		if (rc == 0 && (z->r2_mine & z->r2_peer)) {
			/* Stage R2: the rest of the unit does not come on its lane (a frame of it was lost on the way, and
			 * nothing follows to show it). While this driver waits here it reads no other lane, where what is
			 * sent again and the peer's requests come: after LSTRIPE_R2_GAP_NS the missing frames are given to the
			 * backend as damaged ones, one per call, and it finishes the unit as lost and asks for it. A frame
			 * of it that comes later passes as a stray. */
			uint64_t now = lstripe_now();
			if (!z->unit_wait) {
				z->unit_wait = now;
			} else if (now - z->unit_wait > LSTRIPE_R2_GAP_NS) {
				z->st_cut++;
				z->rx_left--;
				lstripe_next(&z->rx_burst, &z->rx_raw);
				return -EBADMSG;
			}
			return 0;
		}
		if (rc <= 0)
			return rc;
		z->unit_wait = 0;
		z->st_rx_frames[z->rx_cur]++;
		if (*len != lstripe_next(&z->rx_burst, &z->rx_raw) && lstripe_is_hello(*data, *len, &h) && h.stag != z->stag) {
			/* the peer died inside the unit and another process took its place: the hello starts over.
			 * The backend gets it in place of the frame it waits for and judges (a plain link shows it
			 * the same thing) */
			z->rx_left = 0;
			z->head[z->rx_cur] = (struct lstripe_head){ *data, *len, h.fseq, h.stag, 1, h.kind, 1, 0 };
			z->joined[z->rx_cur] = 1;
			lstripe_sync(z, z->rx_cur);
			z->head[z->rx_cur].have = 0;
			z->expect = h.fseq + 1;
			return 1;
		}
		z->rx_left--;
		return 1;
	}
	if (z->synced) {
		/* the next unit is most often on the lane of the last one: take it there without polling the others */
		unsigned i = z->rx_cur;
		struct lstripe_head *hd = &z->head[i];
		if (!hd->have) {
			int rc = lstripe_fill(z, i);
			if (rc < 0)
				return rc;
			if (!rc && z->poll_every)
				polled = (int)i;        /* nothing there now: not polled a second time below */
		}
		if (hd->have && hd->noseq)
			return lstripe_noseq_out(z, data, len);
		if (hd->have && hd->stag == z->stag && hd->fseq == z->expect) {
			pick = (int)i;
			goto take;
		}
	}
	/* Which lanes this call polls (RDMANY_LANES_POLL): every one while the sequence is not known, or while a lane
	 * holds a unit that is not the awaited one (the awaited one is elsewhere); otherwise the lanes that delivered
	 * one of the last LSTRIPE_ACTIVE units, and the others at one call in poll_every. What a lane has copied out is
	 * looked at whatever the call: it costs no poll. */
	all = z->poll_every <= 1 || !z->synced;
	for (unsigned i = 0; i < z->n && !all; i++)
		if (z->head[i].have && (z->head[i].stag != z->stag || z->head[i].fseq != z->expect))
			all = 1;
	if (!all && ++z->poll_n >= z->poll_every) {
		z->poll_n = 0;
		all = 1;
	}
	for (unsigned i = 0; i < z->n; i++) {
		struct lstripe_head *hd = &z->head[i];
		if (hd->have && z->synced && !hd->noseq && hd->stag == z->stag && (int32_t)(hd->fseq - z->expect) < 0) {
			/* it waited here while its other copy was handed out from another lane (a hello) */
			hd->have = 0;
			lstripe_drop(z, i, hd->data, hd->len, hd->frames, &z->st_stale);
		}
		if (hd->have || (int)i == polled)
			continue;
		if (!all && !(z->store[i] && z->store[i]->n) && z->units_out - z->last_unit[i] >= LSTRIPE_ACTIVE) {
			z->st_quiet++;
			continue;
		}
		int rc = lstripe_fill(z, i);
		if (rc < 0)
			return rc;
	}
	if (lstripe_noseq_out(z, data, len))
		return 1;
	for (unsigned i = 0; i < z->n && pick < 0; i++) {
		struct lstripe_head *hd = &z->head[i];
		if (!hd->have)
			continue;
		if (!z->synced) {
			pick = (int)i;                  /* heads are hellos here: the first one starts the sequence */
			lstripe_sync(z, i);
		} else if (hd->stag != z->stag) {
			other = (int)i;
		} else if (hd->fseq == z->expect) {
			pick = (int)i;
		} else if (hd->kind == TBK_HELLO) {
			early_hello = (int)i;
		} else {
			early = (int)i;
		}
	}
	if (pick < 0 && other >= 0) {
		pick = other;                           /* a peer that started again; nothing of the old sequence is left to hand out */
		lstripe_sync(z, (unsigned)pick);
	}
	if (pick < 0 && (early >= 0 || early_hello >= 0)) {
		/* a unit came before an earlier one on another lane: usual for the time a frame takes */
		if (!z->gap_polls++)
			z->st_early++;
		if (!(z->gap_polls & 63) || z->r2_mine & z->r2_peer) {
			uint64_t now = lstripe_now();
			if (!z->gap_since) {
				z->gap_since = now;
				z->st_waits++;
			} else if ((z->r2_mine & z->r2_peer) && !z->gap_said && early >= 0 &&
				   (z->n == 1 || now - z->gap_since > LSTRIPE_R2_GAP_NS)) {
				/* Stage R2 between the two ends: the unit is lost, not late (at once on a single lane: a later
				 * unit on the only lane shows it). The backend learns of it as of a damaged frame where a unit
				 * begins: it asks for it again, and rewinds this driver. The units held out of turn are dropped
				 * here already, as the rewind would (go-back-N sends them again): a backend that already waits
				 * for a resend asks again but does not rewind, and a unit held at a lane's head hides what
				 * comes behind it there, the unit sent again among it (the Macs: one lane, the link given up
				 * after 2 s) */
				z->gap_said = 1;
				z->st_gaps++;
				z->rewinding = 1;
				for (unsigned k = 0; k < z->n; k++) {
					struct lstripe_head *hk = &z->head[k];
					if (hk->have && !hk->noseq && hk->stag == z->stag && hk->fseq != z->expect) {
						hk->have = 0;
						lstripe_drop(z, k, hk->data, hk->len, hk->frames, &z->st_rewound);
					}
				}
				return -EBADMSG;
			} else if ((z->r2_mine & z->r2_peer) && z->gap_said && now - z->gap_since > z->gap_ns) {
				/* Stage R2: still nothing of it after the backend was told. The backend's retries decide
				 * when the link is given up, not this driver: it is told again */
				z->gap_said = 0;
				z->gap_since = now;
			} else if (early_hello >= 0 && now - z->gap_since > LSTRIPE_HELLO_GAP_NS) {
				pick = early_hello;     /* hellos may be lost while the ends meet: the backend judges the jump */
				lstripe_sync(z, (unsigned)pick);
			} else if (now - z->gap_since > z->gap_ns) {
				int w = early >= 0 ? early : early_hello;
				fprintf(stderr, "rdmany: stripe %s: frame %u has not come on any lane for %llu ms while lane %s holds "
					"frame %u: a lane lost frames or stopped\n", z->l.spec, z->expect,
					(unsigned long long)((now - z->gap_since) / 1000000ull), z->lane[w]->spec, z->head[w].fseq);
				return -EIO;
			}
		}
	}
	if (pick < 0) {
		if (z->ahead && (early >= 0 || early_hello >= 0)) {
			/* the awaited unit is on no lane yet: the lanes that hold a later one keep going (lstripe_ahead).
			 * Nothing is handed out at this call: the copies may be written */
			for (unsigned i = 0; i < z->n; i++) {
				if (!z->head[i].have)
					continue;
				int rc = lstripe_ahead(z, i);
				if (rc < 0)
					return rc;
			}
		}
		if (z->verbose) {
			/* debugging: what the lanes hold when nothing has been handed out for a while */
			uint64_t now = lstripe_now();
			if (!z->dbg_idle_since)
				z->dbg_idle_since = now;
			else if (now - z->dbg_idle_since > 1000000000ull) {
				z->dbg_idle_since = now;
				fprintf(stderr, "rdmany: stripe %s: nothing handed out for 1 s: expect %u, rewinding %d, gap %llu ms",
					z->l.spec, z->expect, z->rewinding,
					z->gap_since ? (unsigned long long)((now - z->gap_since) / 1000000ull) : 0ull);
				for (unsigned k = 0; k < z->n; k++)
					fprintf(stderr, "; lane %u: head %s fseq %u frames %u, skip %u", k, z->head[k].have ? "held" : "none",
						z->head[k].fseq, z->head[k].frames, z->skip[k]);
				fputc('\n', stderr);
			}
		}
		return 0;
	}
	z->dbg_idle_since = 0;
take:;
	struct lstripe_head *hd = &z->head[pick];
	hd->have = 0;
	if (pick == 0)
		z->rewinding = 0;               /* the home lane is in turn again */
	z->gap_said = 0;
	*data = hd->data;
	*len = hd->len;
	z->rx_cur = (unsigned)pick;
	z->rx_left = hd->frames - 1;
	z->unit_wait = 0;
	lstripe_rest(hd->data, hd->len, &z->rx_burst, &z->rx_raw);
	z->expect = hd->fseq + hd->frames;
	z->gap_polls = 0;
	z->gap_since = 0;
	z->st_rx_units[pick]++;
	z->last_unit[pick] = ++z->units_out;
	return 1;
}

/* Stage R2 (link.h, rx_rewind): the backend gave up what came after the unit that begins at frame fseq and waits
 * for the peer to send again from there. That unit is the next one again; the rest of a unit being handed out is
 * dropped on its lane, and units behind it waiting at the lanes' heads are dropped at the next look. */
static void lstripe_rx_rewind(struct rdmany_link_end *l, uint32_t fseq)
{
	struct lstripe *z = (struct lstripe *)l;

	if (!z->synced)
		return;
	if (z->rx_left) {
		unsigned i = z->rx_cur;
		z->skip[i] = z->rx_left;
		z->skip_burst[i] = z->rx_burst;
		z->skip_raw[i] = z->rx_raw;
		z->rx_left = 0;
	}
	z->expect = fseq;
	z->gap_polls = 0;
	z->gap_since = 0;
	z->st_rewinds++;
	/* What is sent again comes on the home lane, in order, behind what was in flight there. Until a unit is taken
	 * from that lane again, a unit that reaches any lane's head out of turn is dropped (go-back-N sends it again),
	 * so that it hides neither the unit sent again behind it on the home lane nor, on another lane, the frames
	 * outside the sequence behind it (the peer's requests to send again: each end's could wait behind the other
	 * end's early unit). */
	z->rewinding = 1;
	for (unsigned k = 0; k < z->n; k++) {
		struct lstripe_head *hd = &z->head[k];
		if (hd->have && !hd->noseq && hd->fseq != fseq) {
			hd->have = 0;
			lstripe_drop(z, k, hd->data, hd->len, hd->frames, &z->st_rewound);
		}
	}
}

/* Stage R2 (link.h, tx_want): the next space must hold `bytes`, a unit sent again, whatever this driver's own sizes
 * (a planned store's shares). */
static void lstripe_tx_want(struct rdmany_link_end *l, size_t bytes)
{
	struct lstripe *z = (struct lstripe *)l;

	z->want_min = bytes;
}

static int lstripe_peer_gone(struct rdmany_link_end *l)
{
	struct lstripe *z = (struct lstripe *)l;

	if (!z->lops->peer_gone)
		return 0;
	for (unsigned i = 0; i < z->n; i++)
		if (z->lops->peer_gone(z->lane[i]))
			return 1;
	return 0;
}

/* This end's transmit side over all lanes (link.h, tx_state): the sums of the lanes' readings; -1 when a lane
 * cannot tell. */
static int lstripe_tx_state(struct rdmany_link_end *l, uint64_t *left, uint32_t *pending)
{
	struct lstripe *z = (struct lstripe *)l;
	uint64_t sum_left = 0;
	uint32_t sum_pending = 0;

	if (!z->lops->tx_state)
		return -1;
	for (unsigned i = 0; i < z->n; i++) {
		uint64_t lf;
		uint32_t pd;
		if (z->lops->tx_state(z->lane[i], &lf, &pd))
			return -1;
		sum_left += lf;
		sum_pending += pd;
		if (i && !(z->m_peer_heard & (1u << i)) && pd > z->st_unheard_max)
			z->st_unheard_max = pd;         /* one at a time there (lstripe_house, lstripe_tx_ctl): at most 1 */
	}
	*left = sum_left;
	*pending = sum_pending;
	return 0;
}

/* the peer's word on its receive ring is about each of its lanes: every lane's driver is told */
static void lstripe_peer_keeps_rx(struct rdmany_link_end *l, int keeps)
{
	struct lstripe *z = (struct lstripe *)l;

	if (!z->lops->peer_keeps_rx)
		return;
	for (unsigned i = 0; i < z->n; i++)
		z->lops->peer_keeps_rx(z->lane[i], keeps);
}

/* ---- lanes ---------------------------------------------------------------------------- */

static void lstripe_close(struct rdmany_link_end *l)
{
	struct lstripe *z = (struct lstripe *)l;

	if (z->verbose || z->stats) {
		/* a peer that departed and was not heard again: its lanes as they stood then, and said so */
		int gone = !z->peer_aware && z->gone_valid;
		uint32_t dup = gone ? z->gone_dup : z->m_dup, heard = gone ? z->gone_heard : z->m_peer_heard;

		for (unsigned i = 0; i < z->n; i++)
			fprintf(stderr, "rdmany: stripe %s: lane %s: sent units=%llu frames=%llu, received units=%llu frames=%llu, "
				"probes=%llu (%llu looks found the one before still in the link), %s%s\n", z->l.spec, lstripe_name(z, i),
				(unsigned long long)z->st_tx_units[i], (unsigned long long)z->st_tx_frames[i],
				(unsigned long long)z->st_rx_units[i], (unsigned long long)z->st_rx_frames[i],
				(unsigned long long)z->st_probes[i], (unsigned long long)z->st_probes_held[i],
				(z->m_bad & (1u << i)) ? "on a cable that is not the peer's" :
				!(z->m_offer & (1u << i)) ? "not offered to the peer" :
				!(dup & (1u << i)) ? "not held by the peer" :
				!(heard & (1u << i)) ? "held by the peer, not heard by it" : "heard by the peer",
				gone ? "; the peer has departed since" : "");
		fprintf(stderr, "rdmany: stripe %s: sequences started=%llu, frames behind the sequence dropped=%llu, strays dropped=%llu, "
			"units that came early=%llu, of which waited long=%llu; units on the home lane=%llu, on the others=%llu; "
			"reports=%llu (the peer's closing hello on a later lane heard: %llu, reports it raised: %llu); hellos skipped on lanes not heard=%llu, owed copies sent=%llu, the most frames waiting on one "
			"lane not heard=%u; data lanes %u of %u%s; frames copied out ahead of their turn=%llu (at most %u a lane), "
			"polls of quiet lanes left out=%llu (one empty call in %u polls them); lanes let go=%llu\n", z->l.spec,
			(unsigned long long)z->st_resync, (unsigned long long)z->st_stale, (unsigned long long)z->st_stray,
			(unsigned long long)z->st_early, (unsigned long long)z->st_waits, (unsigned long long)z->st_home,
			(unsigned long long)z->st_spread, (unsigned long long)z->st_reports, (unsigned long long)z->st_closing,
			(unsigned long long)z->st_closing_reports, (unsigned long long)z->st_skipped, (unsigned long long)z->st_owed,
			z->st_unheard_max, gone ? (z->gone_nd < z->n ? z->gone_nd : z->n) : z->nd, z->n,
			gone ? " (when the peer departed)" : z->peer_aware ? "" : " (the peer said nothing of its lanes)",
			(unsigned long long)z->st_ahead,
			z->ahead, (unsigned long long)z->st_quiet, z->poll_every ? z->poll_every : 1, (unsigned long long)z->st_letgo);
		if (z->st_damaged || z->st_rewinds || z->st_gaps || z->st_cut || (z->r2_mine & z->r2_peer))
			fprintf(stderr, "rdmany: stripe %s: stage R2 (%s): %llu frames came damaged on the lanes, %llu rewinds to a unit "
				"sent again, %llu units out of turn dropped meanwhile, %llu units reported lost after %llu ms, %llu "
				"units behind the sequence handed out, %llu frames of a unit that did not come given up\n", z->l.spec,
				(z->r2_mine & z->r2_peer) ? "both ends" : z->r2_mine ? "this end only, as far as this driver knows" :
				z->r2_peer ? "the peer only" : "neither end",
				(unsigned long long)z->st_damaged, (unsigned long long)z->st_rewinds, (unsigned long long)z->st_rewound,
				(unsigned long long)z->st_gaps, LSTRIPE_R2_GAP_NS / 1000000ull, (unsigned long long)z->st_behind,
				(unsigned long long)z->st_cut);
	}
	for (unsigned i = 0; i < z->n; i++) {
		if (z->lane[i])
			z->lops->close(z->lane[i]);
		if (z->store[i]) {
			free(z->store[i]->len);
			free(z->store[i]->buf);
			free(z->store[i]);
		}
	}
	for (unsigned i = 0; i < z->nparked; i++)
		z->lops->close(z->parked[i]);   /* the lanes let go (lstripe_compact) */
	free(z);
}

/* The tags of the lane list: RDMANY_LANES, or `dflt`; "" is the lower driver's plain name. *given: the
 * variable was set. */
static int lstripe_tags(char tags[][16], int max, const char *dflt, int *given)
{
	const char *v = getenv("RDMANY_LANES");
	int n = 0;

	*given = v && *v;
	if (!*given)
		v = dflt;
	else if (!strcmp(v, "off"))
		v = "-";
	while (*v && n < max) {
		size_t k = strcspn(v, ",");
		if (k && k < 16) {
			memcpy(tags[n], v, k);
			tags[n][k] = 0;
			if (!strcmp(tags[n], "-"))
				tags[n][0] = 0;
			n++;
		}
		v += k;
		if (*v == ',')
			v++;
	}
	return n;
}

static int lstripe_enumerate(const struct rdmany_link_ops *lower, char specs[][RDMANY_SPEC_MAX], int max)
{
	char low[LSTRIPE_MAX_LANES][RDMANY_SPEC_MAX];
	int found = lower->enumerate(low, LSTRIPE_MAX_LANES), n = 0;
	const char *join = getenv("RDMANY_LANES_JOIN");

	if (join && atoi(join) && found > 1 && max > 0) {
		/* every cable goes to the same host: one link */
		size_t at = 0;
		for (int i = 0; i < found; i++) {
			int k = snprintf(specs[0] + at, RDMANY_SPEC_MAX - at, "%s%s", i ? "+" : "", low[i]);
			if (k < 0 || (size_t)k >= RDMANY_SPEC_MAX - at)
				return 0;
			at += (size_t)k;
		}
		return 1;
	}
	for (int i = 0; i < found && n < max; i++)
		memcpy(specs[n++], low[i], RDMANY_SPEC_MAX);
	return n;
}

static int lstripe_lane_name(char *out, const char *cable, const char *tag)
{
	int k = snprintf(out, RDMANY_SPEC_MAX, "%s%s%s", cable, tag[0] ? "@" : "", tag);
	return k < 0 || k >= RDMANY_SPEC_MAX ? -EINVAL : 0;
}

/* spec: the lower driver's name of a cable, or several joined by "+". */
static int lstripe_open(const struct rdmany_link_ops *lower, const struct rdmany_link_ops *self, const char *spec, struct rdmany_link_end **out)
{
	char tags[LSTRIPE_MAX_LANES][16], cables[LSTRIPE_MAX_LANES][RDMANY_SPEC_MAX], copy[RDMANY_SPEC_MAX], name[RDMANY_SPEC_MAX];
	const char *v;
	int given, ncab = 0;
	int ntags = lstripe_tags(tags, LSTRIPE_MAX_LANES, "-,11", &given);
	struct rdmany_link_end *first;
	int rc;

	snprintf(copy, sizeof(copy), "%s", spec);
	for (char *save = NULL, *c = strtok_r(copy, "+", &save); c; c = strtok_r(NULL, "+", &save)) {
		if (ncab == LSTRIPE_MAX_LANES) {
			fprintf(stderr, "rdmany: stripe %s: more than %d cables\n", spec, LSTRIPE_MAX_LANES);
			return -EINVAL;
		}
		snprintf(cables[ncab++], RDMANY_SPEC_MAX, "%s", c);
	}
	if (!ncab || !ntags)
		return -EINVAL;
	/* lane 0 first: it is required, and its driver says how many ring pairs to take when not told */
	if (lstripe_lane_name(name, cables[0], tags[0]))
		return -EINVAL;
	if ((rc = lower->open(name, &first)))
		return rc;
	int cut = 0;
	if (first->lanes_max && (unsigned)ntags > first->lanes_max) {
		/* the module holds this end to lanes_max ring pairs per cable (rdmany_tb's attribute): no claim beyond it.
		 * Asked for by RDMANY_LANES: one line; the driver's default: the one-lane line below says it */
		if (given)
			fprintf(stderr, "rdmany: stripe %s: %d ring pairs per cable asked (RDMANY_LANES) where the module allows "
				"%u at this position (its lanes_max): %u opened; root raises it with the RDMA device's attribute "
				"lanes_max\n", spec, ntags,
				first->lanes_max, first->lanes_max);
		ntags = (int)first->lanes_max;
		cut = 2;
	}
	if (!given && first->lanes_dflt && (unsigned)ntags > first->lanes_dflt) {
		if (getenv("RDMANY_DEBUG") && atoi(getenv("RDMANY_DEBUG")))
			fprintf(stderr, "rdmany: stripe %s: %u ring pair%s per cable on this host interface (its driver's "
				"default; RDMANY_LANES asks for more)\n", spec, first->lanes_dflt, first->lanes_dflt == 1 ? "" : "s");
		ntags = (int)first->lanes_dflt;
		cut = 1;
	} else if (given && cut != 2 && first->lanes_dflt && (unsigned)ntags > first->lanes_dflt) {
		fprintf(stderr, "rdmany: stripe %s: %d ring pairs per cable asked (RDMANY_LANES) where this host interface's "
			"default is %u: on AMD a second ring pair is a default only where the module says it has keep_one (a "
			"second lane kept toward a peer that keeps nothing blocked a router's first); opened as "
			"asked\n", spec, ntags, first->lanes_dflt);
	}
	if ((long)ncab * ntags > LSTRIPE_MAX_LANES) {
		fprintf(stderr, "rdmany: stripe %s: more than %d lanes\n", spec, LSTRIPE_MAX_LANES);
		lower->close(first);
		return -EINVAL;
	}
	if (ncab * ntags == 1) {
		/* one lane: the lower driver's link itself, nothing in between, under the name asked for (the
		 * provider knows its links by that name) */
		fprintf(stderr, "rdmany: stripe %s: one lane toward this peer: %s\n", spec, cut == 2 ?
			"the module allows one ring pair per cable at this position (its lanes_max)" : cut ?
			"this host interface's driver advises one ring pair per cable (RDMANY_LANES asks for more)" :
			"RDMANY_LANES names one");
		snprintf(first->spec, sizeof(first->spec), "%s", spec);
		*out = first;
		return 0;
	}

	struct lstripe *z = calloc(1, sizeof(*z));
	if (!z) {
		lower->close(first);
		return -ENOMEM;
	}
	z->lops = lower;
	z->tx_cur = -1;
	z->count = (unsigned)(ncab * ntags);
	z->ncables = (unsigned)ncab;
	z->ntags = (unsigned)ntags;
	z->rings_add = (first->caps & RDMANY_LINK_CAP_RINGS_ADD) && !(first->caps & RDMANY_LINK_CAP_RATE_SHARED);
	z->decide = given ? LSTRIPE_DECIDE_NONE : z->rings_add ? LSTRIPE_DECIDE_SELF : LSTRIPE_DECIDE_PEER;
	z->verbose = (v = getenv("RDMANY_DEBUG")) && atoi(v);
	z->stats = (v = getenv("RDMANY_LANES_STATS")) && atoi(v);
	z->wedge_ns = (v = getenv("RDMANY_TEST_WEDGE_MS")) && *v ? strtoull(v, NULL, 0) * 1000000ull : LSTRIPE_WEDGE_NS;
	z->probe_first = LSTRIPE_PROBE_FIRST_NS;
	z->probe_last = LSTRIPE_PROBE_LAST_NS;
#ifdef RDMANY_TESTING
	/* the suite's build only: the probes' first gap in ms, the last 50 times that (20 and 1000 ms otherwise), for a
	 * scenario that runs many sessions (stripe-report-lost) */
	if ((v = getenv("RDMANY_TEST_TBS_PROBE_MS")) && *v && strtoull(v, NULL, 0)) {
		z->probe_first = strtoull(v, NULL, 0) * 1000000ull;
		z->probe_last = 50 * z->probe_first;
	}
#endif
	z->gap_ns = ((v = getenv("RDMANY_LANES_GAP_MS")) && *v ? strtoull(v, NULL, 0) : 2000ull) * 1000000ull;
	unsigned long unit = (v = getenv("RDMANY_LANES_UNIT")) && *v ? strtoul(v, NULL, 0) : 2;
	if (unit < RDMANY_LINK_BURST_MIN / RDMANY_LINK_FRAME)
		unit = RDMANY_LINK_BURST_MIN / RDMANY_LINK_FRAME;
	if (unit > RDMANY_LINK_BURST_MAX / RDMANY_LINK_FRAME)
		unit = RDMANY_LINK_BURST_MAX / RDMANY_LINK_FRAME;
	z->unit = (size_t)unit * RDMANY_LINK_FRAME;
	z->split_min = (v = getenv("RDMANY_LANES_SPLIT_MIN")) && *v ? (size_t)strtoull(v, NULL, 0) : RDMANY_LINK_FRAME;
	z->home_frames = (v = getenv("RDMANY_LANES_HOME")) && *v ? (uint32_t)strtoul(v, NULL, 0) : 16;
	z->spread = (v = getenv("RDMANY_LANES_SPREAD")) && *v ?
		    (atoi(v) ? LSTRIPE_SPREAD_ALL : LSTRIPE_SPREAD_HOME) : z->rings_add ? LSTRIPE_SPREAD_ALL : LSTRIPE_SPREAD_CABLES;
	/* receive: the first lane's driver advises (struct rdmany_link_end) */
	z->poll_every = (v = getenv("RDMANY_LANES_POLL")) && *v ? (unsigned)strtoul(v, NULL, 0) :
			first->rx_poll_every ? first->rx_poll_every : 1;
	unsigned long ahead = (v = getenv("RDMANY_LANES_AHEAD")) && *v ? strtoul(v, NULL, 0) : first->rx_ahead;
	z->ahead = ahead > LSTRIPE_AHEAD_MAX ? LSTRIPE_AHEAD_MAX : (unsigned)ahead;
	z->l.ops = self;
	snprintf(z->l.spec, sizeof(z->l.spec), "%s", spec);
	z->l.caps = RDMANY_LINK_CAP_HWFC | RDMANY_LINK_CAP_KEEPS_RX | RDMANY_LINK_CAP_R2;
	z->l.caps |= first->caps & RDMANY_LINK_CAP_NO_SEND_FIRST;      /* the position's right, as its first lane has it */
	z->l.rx_window = UINT32_MAX;
	for (int c = 0; c < ncab; c++) {
		for (int t = 0; t < ntags; t++) {
			unsigned x = (unsigned)(c * ntags + t);
			struct rdmany_link_end *ln = NULL;
			if (x == 0) {
				ln = first;
			} else if (lstripe_lane_name(name, cables[c], tags[t]) || (rc = lower->open(name, &ln))) {
				fprintf(stderr, "rdmany: stripe %s: lane %s did not open (%s): the link goes on without it\n", spec, name,
					strerror(-rc));
				continue;
			}
			unsigned i = z->n++;
			z->lane[i] = ln;
			z->idx[i] = (uint8_t)x;
			z->rank[i] = (uint8_t)c;
			if (c < (int)RDMANY_WIRE_LW_CABLES)
				z->cable_name[c] = (uint8_t)ln->cable_id;     /* every lane of a cable has its name */
		}
	}
	if (z->n == 1) {
		/* every other lane is out: the plain link, and its peer sees an end at one lane */
		fprintf(stderr, "rdmany: stripe %s: one lane toward this peer: the others did not open (above): one lane left "
			"(%s), the plain link\n", spec, first->spec);
		free(z);
		snprintf(first->spec, sizeof(first->spec), "%s", spec);
		*out = first;
		return 0;
	}
	/* what this end offers the peer at first: every lane, but where its rings do not add only each cable's first
	 * (the others wait for the peer's word: lstripe_decide) */
	for (unsigned i = 0; i < z->n; i++)
		if (z->decide != LSTRIPE_DECIDE_PEER || z->idx[i] % z->ntags == 0)
			z->m_offer |= 1u << i;
	if (z->decide == LSTRIPE_DECIDE_NONE) {
		char a[24];

		z->said = 1;
		fprintf(stderr, "rdmany: stripe %s: %s toward this peer: %s\n", spec, lstripe_lanes(a, sizeof(a), z->n),
			"RDMANY_LANES asks for them, whatever the two host interfaces");
	}
	for (unsigned i = 0; i < z->n; i++) {
		if (z->lane[i]->rx_window < z->l.rx_window)
			z->l.rx_window = z->lane[i]->rx_window;
		if (!(z->lane[i]->caps & RDMANY_LINK_CAP_HWFC))
			z->l.caps &= ~RDMANY_LINK_CAP_HWFC;     /* one lane without its own flow control: the backend's window for all */
		if (!(z->lane[i]->caps & RDMANY_LINK_CAP_KEEPS_RX))
			z->l.caps &= ~RDMANY_LINK_CAP_KEEPS_RX; /* the hello says it only where every lane's ring is kept */
		if (!(z->lane[i]->caps & RDMANY_LINK_CAP_R2))
			z->l.caps &= ~RDMANY_LINK_CAP_R2;       /* stage R2 where every lane reports a damaged frame in place */
	}
	/* Stage R2 off by default where this link joins cables (link.h, RDMANY_LINK_CAP_R2_COSTS: between two Mac minis on two
	 * cables, at the default unit, about 35 % of the throughput at 4 MiB and 30 % at 64 KiB); a stripe of one
	 * cable's lanes keeps it on (none measured) */
	if (z->ncables > 1 && (z->l.caps & RDMANY_LINK_CAP_R2))
		z->l.caps |= RDMANY_LINK_CAP_R2_COSTS;
	/* the backend's window counts frames whatever their lane: all of them may sit on one, with a hello's copies */
	z->l.rx_window = z->l.rx_window > 64 ? z->l.rx_window - 8 : z->l.rx_window;
	/* a lane's keeper says what it keeps awake (link.h): of the lanes that keep the same thing, the first
	 * goes on and the others give theirs up */
	for (unsigned i = 0; i < z->n; i++) {
		if (z->lane[i]->keep_frame_us > z->l.keep_frame_us)
			z->l.keep_frame_us = z->lane[i]->keep_frame_us;
		if (z->lane[i]->keep_warm_mbps > z->l.keep_warm_mbps)
			z->l.keep_warm_mbps = z->lane[i]->keep_warm_mbps;
		for (unsigned k = 0; k < i; k++)
			if (z->lane[k]->keeper && z->lane[k]->keeper == z->lane[i]->keeper)
				z->lane[i]->keeper = 0;
		if (z->lane[i]->keeper && !z->l.keeper)
			z->l.keeper = z->lane[i]->keeper;
	}
	z->l.port = z->lane[0]->port;
	z->l.peer_port = z->lane[0]->peer_port;
	z->l.cable_id = z->lane[0]->cable_id;
	z->l.speed = z->lane[0]->speed;
	lstripe_peer_reset(z);
	if (z->verbose) {
		fprintf(stderr, "rdmany: stripe %s: %u lanes (", spec, z->n);
		for (unsigned i = 0; i < z->n; i++)
			fprintf(stderr, "%s%s", i ? ", " : "", z->lane[i]->spec);
		fprintf(stderr, "), a store in rounds of bursts of %zu frames, receive window %u frames%s; data %s%s; receive: quiet "
			"lanes polled at one empty call in %u, up to %u frames of a lane copied out ahead of their turn\n",
			z->unit / RDMANY_LINK_FRAME, z->l.rx_window, z->l.caps & RDMANY_LINK_CAP_HWFC ? ", the lanes hold frames back themselves" : "",
			z->spread == LSTRIPE_SPREAD_ALL ? "on every lane the peer has heard" :
			z->spread == LSTRIPE_SPREAD_CABLES && z->ncables > 1 ? "on each cable's first lane (this end's ring pairs do not add, "
			"its cables do)" : "on the home lane (this end's rings do not add)",
			", small units on the home lane while idle",
			z->poll_every ? z->poll_every : 1, z->ahead);
	}
	*out = &z->l;
	return 0;
}

#define LSTRIPE_DRIVER(NAME, LOWER) \
	static int NAME##_enumerate(char specs[][RDMANY_SPEC_MAX], int max) { return lstripe_enumerate(&(LOWER), specs, max); } \
	static int NAME##_open(const char *spec, struct rdmany_link_end **out) { return lstripe_open(&(LOWER), &NAME, spec, out); } \
	const struct rdmany_link_ops NAME = { \
		.name = "stripe", .enumerate = NAME##_enumerate, .open = NAME##_open, .close = lstripe_close, \
		.tx_get = lstripe_tx_get, .tx_put = lstripe_tx_put, .tx_ctl = lstripe_tx_ctl, .rx_next = lstripe_rx_next, \
		.peer_gone = lstripe_peer_gone, .tx_plan = lstripe_tx_plan, .tx_state = lstripe_tx_state, .peer_keeps_rx = lstripe_peer_keeps_rx, \
		.peer_departed = lstripe_peer_departed, \
		.rx_rewind = lstripe_rx_rewind, .tx_want = lstripe_tx_want, \
	};

LSTRIPE_DRIVER(rdmany_link_stripe_sim, rdmany_link_sim)
#ifdef __linux__
LSTRIPE_DRIVER(rdmany_link_stripe_tb_linux, rdmany_link_tb_linux)
#endif
#ifdef __APPLE__
LSTRIPE_DRIVER(rdmany_link_stripe_tb_macos, rdmany_link_tb_macos)           /* lanes "<cable>@<hop>": the cable's two services, channels 0 and 1 */
#endif
