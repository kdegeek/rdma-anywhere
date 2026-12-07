/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * transport.h - rdma-anywhere message transport over the host-to-host write window.
 *
 * A node is one endpoint attached to the fabric. A channel is one ordered,
 * loss-free, credit-controlled message stream to a peer (one queue pair).
 * Wire layout and rules: the engine's design notes, sections 6 and 7.
 *
 * Threading: calls on one channel must be serialized by the caller (the verbs
 * layer holds the queue pair's lock). Different channels may be used from
 * different threads.
 */
#ifndef RDMANY_TRANSPORT_H
#define RDMANY_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>

#include "rdmany/backend.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- wire layout -------------------------------------------------------- */

/* A pair's area (the engine's design notes, sections 6 and 26): the header page (the writer's header), then the table of
 * 2^k channel slots, where the slot of a channel sits at its receiving queue pair's index (the low k bits of that
 * queue pair's number, k announced in the receiver's header), then the payload from the announced payload base. */
#define RDMANY_BLOCK_SIZE       0x4000u     /* header page: first 16 KiB of an area */
#define RDMANY_TABLE            0x4000u     /* slot table: slot of index i at RDMANY_TABLE + i * RDMANY_SLOT_SIZE */
#define RDMANY_SLOT_SIZE        0x800u
#define RDMANY_SLOT_LOG2        11u
#define RDMANY_PAGE_SIZE        0x4000u     /* the unit of the backed-page bitmap: 8 slots */
#define RDMANY_PAGE_LOG2        14u
#define RDMANY_RING_LEN         82u         /* records of 16 bytes and credits of 8: 0x40 + 82 * 24 = 0x7F0 of the slot */

/* header */
#define RDMANY_HDR_MAGIC        0x00u       /* u32, written last */
#define RDMANY_HDR_VERSION      0x04u       /* u32 */
#define RDMANY_HDR_SESSION      0x08u       /* u64, random, never 0 */
#define RDMANY_HDR_STATE        0x10u       /* u32: RDMANY_STATE_* */
#define RDMANY_HDR_OWNER_PORT   0x14u       /* u32 */
#define RDMANY_HDR_PEER_PORT    0x18u       /* u32 */
#define RDMANY_HDR_LAYOUT       0x1Cu       /* u32: RDMANY_LAYOUT(ring length, k). A reader refuses a peer whose version, ring
                                          * length, slot or page size differs from its own, with a line (docs, section 6) */
#define RDMANY_HDR_PAYLOAD      0x20u       /* u32: payload base in 16 KiB units: RDMANY_TABLE + the table, 2^k slots */
#define RDMANY_HDR_BITMAP       0x400u      /* 1 KiB, u64 words: bit p = page p of the table the reader writes, in the
                                          * writer's memory, is backed: the reader may write the slots it holds */
#define RDMANY_HDR_BITMAP_LEN   0x400u
#define RDMANY_HDR_ARRIVAL      0x800u      /* reserved, 0: a pair counter, then from 0x1000 one u64 per 64 indices */
#define RDMANY_HDR_RESERVED     0x3000u     /* reserved, 0: a per-pair credit pool, a host-level channel's state */
#define RDMANY_LAYOUT(ring, k)  ((uint32_t)(ring) | (uint32_t)(k) << 8 | RDMANY_SLOT_LOG2 << 16 | RDMANY_PAGE_LOG2 << 24)
#define RDMANY_LAYOUT_K(v)      (((v) >> 8) & 0xFFu)
#define RDMANY_LAYOUT_SAME(a, b) (((a) & 0xFFFF00FFu) == ((b) & 0xFFFF00FFu))   /* all but k */
#define RDMANY_HDR_MAGIC_VALUE  0x424D4452u /* bytes "RDMB" */
#define RDMANY_HDR_VERSION_VALUE 3u    /* 3: the queue-pair-indexed table, records of 16 bytes, and a channel up only
                                     * once the peer's slot echoes its own (RDMANY_CH_ECHO_GEN). A peer of another
                                     * version is refused (transport.c, peer_header_ours) */
#define RDMANY_STATE_READY      1u
#define RDMANY_STATE_CLOSED     2u

/* channel slot of index i at RDMANY_TABLE + i * RDMANY_SLOT_SIZE */
#define RDMANY_CH_STATE         0x00u       /* u32: 0 free, RDMANY_CH_OPEN, RDMANY_CH_CLOSED; written last */
#define RDMANY_CH_GEN           0x04u       /* u32 */
#define RDMANY_CH_SRC_QPN       0x08u       /* u32: the owner's queue pair */
#define RDMANY_CH_DST_QPN       0x0Cu       /* u32: the peer's queue pair */
#define RDMANY_CH_FLAGS         0x10u       /* u32: RDMANY_CHF_*, what the owner asks of its peer; written before the state */
#define RDMANY_CHF_ACK          1u          /* "say in your RDMANY_CH_TAKEN how many of my messages you have taken" */
#define RDMANY_CH_TAKEN         0x18u       /* u64: messages of the peer's that the owner has taken (its receives completed
                                          * with them); kept only when the peer's slot asks. Never decreases */
#define RDMANY_CH_ECHO_GEN      0x20u       /* u32: the generation of the peer's slot that the owner's channel took for its
                                          * binding (0: none yet); a channel is up only once the peer's slot names its
                                          * own slot's generation here (transport.c, chan_slow). 0 from the set-up */
#define RDMANY_CH_REC           0x40u       /* record[RDMANY_RING_LEN], RDMANY_REC_STRIDE bytes each */
#define RDMANY_CH_CRED          0x560u      /* u64[RDMANY_RING_LEN] */
#define RDMANY_REC_STRIDE       16u         /* a record: its head (u64, below) at +0, its tail (u64) at +RDMANY_REC_TAIL */
#define RDMANY_REC_TAIL         8u          /* the tail: 0 from the slot's set-up; stored, before the head, only for a
                                          * record whose head says RDMANY_REC_IMM, and read only after such a head was
                                          * taken (a tail left from an earlier lap is never read): the immediate in
                                          * its low 32 bits, the tail flags (RDMANY_TAIL_*) in its high 32 */
#define RDMANY_CH_OPEN          1u
#define RDMANY_CH_CLOSED        2u

/* record's head: valid | flags | sequence (28 bits) | length (32 bits); the head commits the record */
#define RDMANY_REC_VALID        (1ull << 63)
#define RDMANY_REC_LEN_ERROR    (1ull << 60)
#define RDMANY_REC_EAGER        (1ull << 61) /* the payload is in the extent of the EAGER form of the credit */
#define RDMANY_REC_IMM          (1ull << 62) /* the record's tail holds an immediate (a send with immediate, or with
					   * RDMANY_TAIL_WRITE a write with immediate) */
#define RDMANY_REC_SEQ_MASK     0x0FFFFFFFull
#define RDMANY_REC(seq, len, flags) \
	(RDMANY_REC_VALID | (flags) | (((uint64_t)(seq) & RDMANY_REC_SEQ_MASK) << 32) | (uint32_t)(len))
#define RDMANY_REC_SEQ(v)       (((v) >> 32) & RDMANY_REC_SEQ_MASK)
#define RDMANY_REC_LEN(v)       ((uint32_t)(v))

/* record's tail (with RDMANY_REC_IMM): immediate (32 bits, as the sender's application gave it) | flags << 32. A flag
 * this release does not know ends the channel. */
#define RDMANY_TAIL(imm, flags) ((uint64_t)(uint32_t)(imm) | (uint64_t)(uint32_t)(flags) << 32)
#define RDMANY_TAIL_IMM(t)      ((uint32_t)(t))
#define RDMANY_TAIL_FLAGS(t)    ((uint32_t)((t) >> 32))
#define RDMANY_TAIL_WRITE       1u          /* a write with immediate: the record carries no payload, and the receiver takes
					  * the message's length from the write its back end applied before the record
					  * (rdmany_rma_ops.wimm_pop), never from the record */
#define RDMANY_TAIL_KNOWN       RDMANY_TAIL_WRITE

/* credit: valid | sequence (11 bits) | offset in 64-byte units (26 bits) | eager (1 bit) | capacity (25 bits).
 * An eager credit is issued before the application posted the receive (RDMANY_EAGER): the sender may use it
 * for a message that fits, and waits (it never fails) when the message is larger; the receiver replaces it
 * by the posted form, in the same ring entry, when the posted receive differs. The record says which form
 * the sender used. */
#define RDMANY_CRED_VALID       (1ull << 63)
#define RDMANY_CRED_SEQ_MASK    0x7FFull
#define RDMANY_CRED_UNIT        64u
#define RDMANY_CRED_CAP_MAX     0x1FFFFFFu
#define RDMANY_CRED_EAGER       (1ull << 25)
#define RDMANY_CRED(seq, off, cap) \
	(RDMANY_CRED_VALID | (((uint64_t)(seq) & RDMANY_CRED_SEQ_MASK) << 52) | \
	 ((uint64_t)((off) / RDMANY_CRED_UNIT) << 26) | (uint64_t)(cap))
#define RDMANY_CRED_SEQ(v)      (((v) >> 52) & RDMANY_CRED_SEQ_MASK)
#define RDMANY_CRED_OFF(v)      ((((v) >> 26) & 0x3FFFFFFull) * RDMANY_CRED_UNIT)
#define RDMANY_CRED_CAP(v)      ((uint32_t)((v) & RDMANY_CRED_CAP_MAX))

/* Queue pair numbers (24 bits): generation << k | index. The index names the queue pair's slot in the table of
 * slots a peer writes in this host's memory; k is the endpoint's (rdmany_node_info.qpn_bits), at most this. Indices 0
 * and 1 are never handed out (1: a host-level service), nor 2^k - 1 (so that 0xFFFFFF, the datagrams' multicast
 * number, never is). The generation changes each time an index is handed out again. */
#define RDMANY_QPN_BITS_MAX     16u
#define RDMANY_QPN_IDX_FIRST    2u

/* Largest message, as Apple's note gives it for its own stack. */
#define RDMANY_MSG_MAX          16773120u

/* ---- API ---------------------------------------------------------------- */

struct rdmany_node;
struct rdmany_chan;

/* Buffers of one send or receive: what a queue pair may ask for as max_send_sge and max_recv_sge (UCX's rc_verbs
 * asks for 5 send entries, and its inline active messages carry up to 8). Local arrays only: nothing on the wire. */
#define RDMANY_MAX_IOV 8

struct rdmany_iov {
	void *base;
	size_t len;
};

/* Does one of a receive's entries name `lkey`, the key of a region being deregistered? What marks a receive dead at a
 * deregistration (rdmany_chan_forget_recv, and the verbs layer's lists: verbs_front.c, recv_forget), for every kind of receive
 * queue: by the key its entry names, never by its address, so that a receive posted with the key of another region
 * over the same memory stays alive, as on InfiniBand (N7). Keys are never 0; 0 names no region. */
static inline int rdmany_keys_name(const uint32_t *keys, int n, uint32_t lkey)
{
	for (int i = 0; i < n; i++)
		if (keys[i] == lkey)
			return 1;
	return 0;
}

struct rdmany_rx {
	uint64_t cookie;
	uint32_t len;        /* bytes received (the sender's length on an error); a write with immediate: the write's */
	int status;          /* 0, RDMANY_RX_LEN_ERROR or RDMANY_RX_DEAD */
	unsigned flags;      /* RDMANY_RX_IMM, RDMANY_RX_WRITE */
	uint32_t imm;        /* RDMANY_RX_IMM: the immediate, as the sender's application gave it */
};
#define RDMANY_RX_LEN_ERROR 1
#define RDMANY_RX_DEAD      2       /* its memory was deregistered after its post: nothing of the message was stored */
#define RDMANY_RX_IMM       1u      /* the message carried an immediate */
#define RDMANY_RX_WRITE     2u      /* it was a write with immediate: nothing was placed in the receive's buffers */

struct rdmany_node_info {
	uint32_t port;           /* card port of this endpoint */
	uint32_t cable_id;
	uint32_t link;           /* RDMANY_CTL_LINK as read at open */
	uint32_t window_log2;
	uint32_t slots;
	uint32_t caps;           /* backend capabilities */
	int direct;              /* direct placement in use */
	size_t max_msg;          /* largest message one receive can take */
	uint32_t qpn_bits;       /* k: a queue pair number of this endpoint is generation << k | index, the index naming
	                          * its slot in the table its peers write (RDMANY_QPN_BITS_MAX at most) */
	char spec[RDMANY_SPEC_MAX];
	const char *backend;
};

struct rdmany_stats {
	uint64_t tx_msgs, tx_bytes, tx_nocredit;
	uint64_t rx_msgs, rx_bytes, rx_direct, rx_bounce;
	uint64_t credits, credit_stalls;
};

/* Attach one endpoint: control page handshake and registration of a receive
 * area for every peer slot (docs, section 5.1). A window toward a peer that
 * is already there is brought up before it returns; over a cable that first
 * waits for the peer's answer to the hello, up to RDMANY_OPEN_WAIT_US
 * (default 5000; 0: one look). */
int rdmany_node_open(const struct rdmany_backend_ops *ops, const char *spec, struct rdmany_node **out);
void rdmany_node_close(struct rdmany_node *node);
void rdmany_node_get_info(const struct rdmany_node *node, struct rdmany_node_info *info);
/* A registered buffer is going away: drop its direct mappings. */
void rdmany_node_forget_region(struct rdmany_node *node, void *va, size_t len);
/* Sending straight from a registered buffer (a backend that can; nothing
 * happens with the others). Between begin and end, rdmany_chan_send calls of
 * this thread may leave frames that point into [va, va + len) instead of
 * copying. end returns 0 when everything was copied, else a mark: the buffer
 * must stay unchanged until rdmany_node_tx_done(mark) is not 0 (1: the frames
 * have left this host; negative: they never will, link or peer gone). */
void rdmany_node_tx_inplace_begin(struct rdmany_node *node, void *va, size_t len);
uint64_t rdmany_node_tx_inplace_end(struct rdmany_node *node);
int rdmany_node_tx_done(struct rdmany_node *node, uint64_t mark);
/* The backend's handle of an attached endpoint, for tools that take DMA memory of their own. */
struct rdmany_link_ep *rdmany_node_debug_ep(struct rdmany_node *node);
/* A link that sends again what was lost (stage R2 of the cable backends): how many times one unit of frames that
 * carried this channel's messages was reported lost more than `retries` times in a row (rdmany_backend_ops, link_over).
 * 0 where the back end keeps no such count. */
uint32_t rdmany_chan_link_over(const struct rdmany_chan *chan, unsigned retries);
/* Bench tools only: the receive area of peer slot `slot` (its peer's card port,
 * this process's mapping, length, bus address); -ENOENT if the slot has none. */
int rdmany_node_debug_slot_area(struct rdmany_node *node, unsigned slot, uint32_t *port, void **va, size_t *len, uint64_t *bus);
/* Control page access for tools (slow). */
int rdmany_node_ctl_read(struct rdmany_node *node, uint32_t off, uint32_t *val);
int rdmany_node_ctl_write(struct rdmany_node *node, uint32_t off, uint32_t val);

/* Bind a queue pair to a peer. Waits (bounded by RDMANY_CONNECT_TIMEOUT_MS,
 * default 30000) until the window toward the peer is installed. The channel
 * becomes usable when the peer has opened the reverse binding; sends and
 * receives posted before that wait. */
int rdmany_chan_open(struct rdmany_node *node, uint32_t peer_port, uint32_t src_qpn, uint32_t dst_qpn,
		  unsigned rq_depth, struct rdmany_chan **out);
/* The same with RDMANY_CHAN_*. RDMANY_CHAN_ACKED (a reliable queue pair): the peer is asked to say how many of
 * this side's messages it has taken (RDMANY_CHF_ACK), which rdmany_chan_taken reads; every library of this format
 * keeps RDMANY_CH_TAKEN when asked. */
#define RDMANY_CHAN_ACKED 1u
/* RDMANY_CHAN_SHARED (a queue pair attached to a shared receive queue): the channel's receives are not posted to it.
 * Its credits are offered unbound (rdmany_chan_offer), in the posted form and in the receive area's arena, so a peer
 * sees ordinary credits; a message that has come waits there (rdmany_chan_peek) until the caller gives it a receive
 * (rdmany_chan_take). No eager credits; rdmany_chan_post_recv and rdmany_chan_poll_recv are not for such a channel. */
#define RDMANY_CHAN_SHARED 2u
int rdmany_chan_open_flags(struct rdmany_node *node, uint32_t peer_port, uint32_t src_qpn, uint32_t dst_qpn,
			unsigned rq_depth, unsigned flags, struct rdmany_chan **out);
/* Messages sent on the channel so far: the number of the latest one. */
uint64_t rdmany_chan_sent(const struct rdmany_chan *chan);
/* How many of this side's messages the peer has taken (a receive of its queue pair completed with each).
 * 0 with *taken; -EAGAIN while the channel is not up; -EPIPE once it is dead, with *taken the peer's last
 * word (0 if it never came up). RDMANY_CHAN_ACKED only. */
int rdmany_chan_taken(struct rdmany_chan *chan, uint64_t *taken);
void rdmany_chan_close(struct rdmany_chan *chan);

/* 0: sent (payload, fence, record). -EAGAIN: no credit yet, or the channel is
 * not established yet; call again. -EMSGSIZE: larger than the receive it would
 * have used; that receive completes with a length error. -EPIPE: dead. */
int rdmany_chan_send(struct rdmany_chan *chan, const struct rdmany_iov *iov, int niov);

/* Queue a receive of up to RDMANY_MAX_IOV buffers, or of none (a receive of capacity 0: it takes a message of no
 * payload; anything longer completes it with a length error). region/region_len: the
 * registered region that contains iov[0] (for direct placement), or NULL. keys: the keys its entries name, one per
 * buffer (rdmany_chan_forget_recv), or NULL.
 * 0; -ENOBUFS: queue full; -EMSGSIZE: can never be placed; -EPIPE: dead. */
int rdmany_chan_post_recv(struct rdmany_chan *chan, const struct rdmany_iov *iov, int niov, uint64_t cookie,
		       void *region, size_t region_len, const uint32_t *keys);
/* The same for a receive whose memory was deregistered before it could be posted: it takes its place with its
 * capacity (never placed in caller memory) and completes RDMANY_RX_DEAD when its message comes, storing nothing. */
int rdmany_chan_post_recv_dead(struct rdmany_chan *chan, const struct rdmany_iov *iov, int niov, uint64_t cookie);
/* The region of key `lkey` is deregistered: every receive posted on the channel with an entry that names it is dead
 * from now on (its place in caller memory, if any, closes; nothing is stored for it; it completes RDMANY_RX_DEAD, except
 * as the receive of a write with immediate, whose buffers are not touched). */
void rdmany_chan_forget_recv(struct rdmany_chan *chan, uint32_t lkey);

/* 1: one message received, *rx filled. 0: nothing. -EPIPE: dead. */
int rdmany_chan_poll_recv(struct rdmany_chan *chan, struct rdmany_rx *rx);
/* The channel's queue pair failed (verbs_front.c, qp_set_state): the channel dies if it has not. drain: the messages that
 * had arrived whole are still taken by rdmany_chan_poll_recv, rdmany_chan_peek and rdmany_chan_take, in order, before those
 * calls say -EPIPE (as completions InfiniBand made at their arrival); 0: none is (a reliable queue pair failed by a
 * message larger than its receive, after which InfiniBand takes nothing more). A channel that dies by itself (its
 * peer closed, was lost or broke a rule) keeps those that had arrived the same way. */
void rdmany_chan_stop(struct rdmany_chan *chan, int drain);
/* On a dead channel: pop one posted receive. 1 with *cookie, or 0. A shared channel's unbound credits are given
 * back on the way, with no cookie. */
int rdmany_chan_flush_recv(struct rdmany_chan *chan, uint64_t *cookie);

/* RDMANY_CHAN_SHARED only. rdmany_chan_offer: keep `want` unbound credits of capacity `cap` outstanding (at most the
 * channel's receive depth and the credit ring), as placement allows; credits already out are never taken back.
 * Returns the number outstanding (offered and not yet taken). rdmany_chan_peek: 1 when the channel's next message has
 * come and waits for a receive (*len its length; *len_error when it came as a length error: it did not fit its
 * credit, and no payload was written), 0 when nothing has come, -EPIPE when the channel is dead (only once no
 * message waits: what came before a close is taken first). rdmany_chan_take: that message goes into this receive
 * (copied out of the arena); 1 with *rx (status RDMANY_RX_LEN_ERROR when it is longer than the receive, or came as a
 * length error; RDMANY_RX_DEAD, nothing copied, when `dead`: the receive's memory was deregistered), 0 when nothing
 * waits, -EPIPE when the record broke the channel's rules (the receive is not used). */
unsigned rdmany_chan_offer(struct rdmany_chan *chan, unsigned want, uint32_t cap);
int rdmany_chan_peek(struct rdmany_chan *chan, uint32_t *len, int *len_error);
int rdmany_chan_take(struct rdmany_chan *chan, const struct rdmany_iov *iov, int niov, uint64_t cookie, int dead,
		  struct rdmany_rx *rx);

/* 1 when both directions are established, 0 not yet, -EPIPE dead. Drives the
 * set-up when called. */
/* A commit point for a caller that has no channel call to make: what this host's calls wrote toward its
 * peers leaves now, and what arrived is applied (a no-op where memory is written by the peer's DMA). */
void rdmany_node_commit(struct rdmany_node *node);
/* 1 when the channel is dead because the peer closed in order (its queue pair, or its whole process, with its
 * goodbye): not a loss. 0 otherwise. */
int rdmany_chan_peer_closed(const struct rdmany_chan *chan);
/* 1 when the channel's peer's header in this host's memory reads closed, its magic intact, whatever the channel's
 * state: what the channel's look will take for an orderly departure (verbs_front.c, a queue pair failed before that look:
 * held_progress, an entry whose session ended). After a hello of another process the header is void, and this is 0. */
int rdmany_chan_peer_hdr_closed(const struct rdmany_chan *chan);
/* NULL, or, when the channel is dead because it was refused (its peer runs another release of the library: its
 * header's version or layout word differs from this library's, docs section 6; or no slot can serve its binding:
 * a peer number of no index, or one index of the peer bound twice by this end, section 26), why, naming the values.
 * The transport has said it in a line already; this is for the queue pair's failure. */
const char *rdmany_chan_refused(const struct rdmany_chan *chan);
/* NULL, or, while the channel is not up and its last look found the peer's slot of these numbers without its echo of
 * this binding (RDMANY_CH_ECHO_GEN), or closed, the words that say why it waits: for a queue pair that fails waiting for its
 * peer (verbs_front.c, peer_never_came). */
const char *rdmany_chan_waiting(const struct rdmany_chan *chan);
/* Receives posted on the channel and not yet completed (taken by a message, or flushed). */
unsigned long rdmany_chan_recv_posted(const struct rdmany_chan *chan);
int rdmany_chan_ready(struct rdmany_chan *chan);
/* The channel's set-up steps and the credits of the receives already posted, and nothing else: no message
 * is taken. For a caller that is not the application (which may not be calling). Same result as
 * rdmany_chan_ready. */
int rdmany_chan_settle(struct rdmany_chan *chan);
/* The same without the back end's progress: for a walk over many channels that runs it once per endpoint (verbs_front.c,
 * unsettled_progress), after it, so that what the steps stored leaves. */
int rdmany_chan_settle_quiet(struct rdmany_chan *chan);
/* The endpoint a channel's node runs on (for rdmany_progress). */
struct rdmany_link_ep *rdmany_chan_ep(const struct rdmany_chan *chan);
void rdmany_chan_get_stats(const struct rdmany_chan *chan, struct rdmany_stats *stats);

/* ---- one-sided operations (docs, section 22): back ends with RDMANY_CAP_RMA (backend.h, struct rdmany_rma_ops) ---- */

/* 1 when the node's back end does one-sided operations; rdmany_node_atomic, atomics too. */
int rdmany_node_rma(const struct rdmany_node *node);
int rdmany_node_atomic(const struct rdmany_node *node);
/* A key a peer may name, and its removal (nothing lands in that memory once it returns). */
int rdmany_node_rma_key_add(struct rdmany_node *node, const struct rdmany_rma_key *k);
int rdmany_node_rma_key_del(struct rdmany_node *node, uint32_t key);         /* 0, or -EBUSY (see struct rdmany_rma_ops) */
/* The region of key lkey goes away: reads and atomics whose destination names it drop their data and fail (by key,
 * not by memory: another region over the same memory keeps its reads, N7). */
void rdmany_node_rma_forget(struct rdmany_node *node, uint32_t lkey);
/* The queue pair of the channel as its peer's requests see it (the channel's own numbers are filled in). It is
 * taken out when the channel closes. 0, or a negative errno. */
int rdmany_chan_rma_qp(struct rdmany_chan *chan, struct rdmany_rma_qp *q);
/* Send a request (a write or a read; a write with immediate goes by rdmany_chan_write_imm). 0 sent; -EAGAIN not now
 * (the channel is not up); -EOPNOTSUPP the peer does not take one-sided operations; -EPIPE dead. */
int rdmany_chan_rma_post(struct rdmany_chan *chan, const struct rdmany_rma_req *r);
void rdmany_chan_rma_state(struct rdmany_chan *chan, struct rdmany_rma_state *st);
/* Changes whenever a queue pair's one-sided state may have: a caller looks again at rdmany_chan_rma_state then. */
unsigned rdmany_node_rma_events(const struct rdmany_node *node);
/* A send with immediate: a message whose record carries `imm` in its tail. Returns as rdmany_chan_send. */
int rdmany_chan_send_imm(struct rdmany_chan *chan, const struct rdmany_iov *iov, int niov, uint32_t imm);
/* A write with immediate: the write `w` (kind RDMANY_RMA_WRITE; its flags get RDMANY_RMA_IMM), through the back end, then
 * a message of no payload whose record carries `imm` and RDMANY_TAIL_WRITE, its length the write's. Sent once the
 * message's credit is known: a call that waits for a credit sends nothing. Returns as rdmany_chan_send, and -EOPNOTSUPP
 * when the peer does not take one-sided operations. */
int rdmany_chan_write_imm(struct rdmany_chan *chan, struct rdmany_rma_req *w, uint32_t imm);
/* Datagrams (the engine's design notes, section 24): carried by the back end as operations of its own, never through the
 * window. rdmany_node_dgram_send: as the back end's dgram_send (backend.h), -EOPNOTSUPP where it has none.
 * rdmany_node_dgram_state: RDMANY_DGS_*, RDMANY_DGS_DEAD where it has none. rdmany_node_ep: the back end's endpoint, which the
 * receive hook names (rdmany_dgram_rx_hook). */
int rdmany_node_dgram_send(struct rdmany_node *node, const struct rdmany_dgram *h, const struct rdmany_seg *seg, int nseg);
int rdmany_node_dgram_state(struct rdmany_node *node);
struct rdmany_link_ep *rdmany_node_ep(const struct rdmany_node *node);

/* Profile (RDMANY_PROF=1): a cheap tick and its length in nanoseconds. */
uint64_t rdmany_prof_ticks(void);
double rdmany_prof_ns_per_tick(void);

/* Bench tools only: the payload mapping of the window toward the peer. */
int rdmany_chan_debug_window(struct rdmany_chan *chan, void **wc_base, size_t *wc_len, size_t *peer_area_len);
/* Bench tools only: this host's receive area for the channel's peer. */
int rdmany_chan_debug_area(struct rdmany_chan *chan, void **area, size_t *area_len, uint64_t *bus);
#ifdef RDMANY_TESTING
/* Tests only, in the suite's own copy of the library (RDMANY_TESTING): n bytes stored at window offset off (from
 * RDMANY_BLOCK_SIZE) of the channel's peer, through the backend as the library's own stores go, whatever the peer's
 * credits say, then committed: a peer that does not follow them. 0; -EAGAIN: no window toward the peer yet;
 * -EINVAL: outside the window. */
int rdmany_chan_debug_store(struct rdmany_chan *chan, uint64_t off, const void *src, size_t n);
/* Tests only, the same into this end's header page in the peer's memory (off below RDMANY_BLOCK_SIZE): a process that
 * stores CLOSED into its own header while it lives on (closed-split, rma-closed-late-answer-*). */
int rdmany_chan_debug_store_header(struct rdmany_chan *chan, uint64_t off, const void *src, size_t n);
/* Tests only: RDMANY_TEST_KEEP_FREED=1 (a closed node and a destroyed queue pair marked and kept: transport.c), and
 * whether a channel's node was so closed. */
int rdmany_test_keep_freed(void);
int rdmany_chan_test_node_closed(const struct rdmany_chan *c);
#endif

#ifdef __cplusplus
}
#endif

#endif /* RDMANY_TRANSPORT_H */
