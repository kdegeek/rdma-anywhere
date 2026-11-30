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

#define RDMANY_BLOCK_SIZE       0x4000u     /* outbound block: first 16 KiB of an area */
#define RDMANY_SLOT_SIZE        0x800u
#define RDMANY_NCHAN            7u          /* channel slots 1..7; slot 0 is the header */
#define RDMANY_RING_LEN         124u

/* header, slot 0 */
#define RDMANY_HDR_MAGIC        0x00u       /* u32, written last */
#define RDMANY_HDR_VERSION      0x04u       /* u32 */
#define RDMANY_HDR_SESSION      0x08u       /* u64, random, never 0 */
#define RDMANY_HDR_STATE        0x10u       /* u32: RDMANY_STATE_* */
#define RDMANY_HDR_OWNER_PORT   0x14u       /* u32 */
#define RDMANY_HDR_PEER_PORT    0x18u       /* u32 */
#define RDMANY_HDR_LAYOUT       0x1Cu       /* u32: ring length | channels << 8. A reader refuses a peer whose version or
                                          * layout differs from its own, with a line (docs, section 6) */
#define RDMANY_HDR_FEATURES     0x20u       /* u32: RDMANY_FEAT_*, what this side understands as a sender (0 from older libraries) */
#define RDMANY_FEAT_EAGER       1u          /* eager credits (RDMANY_CRED_EAGER) and RDMANY_REC_EAGER */
#define RDMANY_FEAT_TAKEN       2u          /* as a receiver: keeps RDMANY_CH_TAKEN on a channel whose peer asks (RDMANY_CHF_ACK) */
#define RDMANY_HDR_MAGIC_VALUE  0x424D4452u /* bytes "RDMB" */
#define RDMANY_HDR_VERSION_VALUE 1u
#define RDMANY_STATE_READY      1u
#define RDMANY_STATE_CLOSED     2u

/* channel slot c at c * RDMANY_SLOT_SIZE */
#define RDMANY_CH_STATE         0x00u       /* u32: 0 free, RDMANY_CH_OPEN, RDMANY_CH_CLOSED; written last */
#define RDMANY_CH_GEN           0x04u       /* u32 */
#define RDMANY_CH_SRC_QPN       0x08u       /* u32: the owner's queue pair */
#define RDMANY_CH_DST_QPN       0x0Cu       /* u32: the peer's queue pair */
#define RDMANY_CH_FLAGS         0x10u       /* u32: RDMANY_CHF_*, what the owner asks of its peer; written before the state */
#define RDMANY_CHF_ACK          1u          /* "say in your RDMANY_CH_TAKEN how many of my messages you have taken" */
#define RDMANY_CH_TAKEN         0x18u       /* u64: messages of the peer's that the owner has taken (its receives completed
                                          * with them); kept only when the peer's slot asks. Never decreases */
#define RDMANY_CH_REC           0x40u       /* u64[RDMANY_RING_LEN] */
#define RDMANY_CH_CRED          0x420u      /* u64[RDMANY_RING_LEN] */
#define RDMANY_CH_OPEN          1u
#define RDMANY_CH_CLOSED        2u

/* record: valid | flags | sequence (28 bits) | length (32 bits) */
#define RDMANY_REC_VALID        (1ull << 63)
#define RDMANY_REC_LEN_ERROR    (1ull << 60)
#define RDMANY_REC_EAGER        (1ull << 61) /* the payload is in the extent of the EAGER form of the credit */
#define RDMANY_REC_SEQ_MASK     0x0FFFFFFFull
#define RDMANY_REC(seq, len, flags) \
	(RDMANY_REC_VALID | (flags) | (((uint64_t)(seq) & RDMANY_REC_SEQ_MASK) << 32) | (uint32_t)(len))
#define RDMANY_REC_SEQ(v)       (((v) >> 32) & RDMANY_REC_SEQ_MASK)
#define RDMANY_REC_LEN(v)       ((uint32_t)(v))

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

/* Largest message, as Apple's note gives it for its own stack. */
#define RDMANY_MSG_MAX          16773120u

/* ---- API ---------------------------------------------------------------- */

struct rdmany_node;
struct rdmany_chan;

#define RDMANY_MAX_IOV 4

struct rdmany_iov {
	void *base;
	size_t len;
};

struct rdmany_rx {
	uint64_t cookie;
	uint32_t len;        /* bytes received (the sender's length on an error) */
	int status;          /* 0, or RDMANY_RX_LEN_ERROR */
};
#define RDMANY_RX_LEN_ERROR 1

struct rdmany_node_info {
	uint32_t port;           /* card port of this endpoint */
	uint32_t cable_id;
	uint32_t link;           /* RDMANY_CTL_LINK as read at open */
	uint32_t window_log2;
	uint32_t slots;
	uint32_t caps;           /* backend capabilities */
	int direct;              /* direct placement in use */
	size_t max_msg;          /* largest message one receive can take */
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
struct rdmany_ep *rdmany_node_debug_ep(struct rdmany_node *node);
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
 * this side's messages it has taken, which rdmany_chan_taken reads; a peer whose library cannot (it does not
 * announce RDMANY_FEAT_TAKEN) ends the channel when it comes up, with a message. */
#define RDMANY_CHAN_ACKED 1u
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

/* Queue a receive of up to RDMANY_MAX_IOV buffers. region/region_len: the
 * registered region that contains iov[0] (for direct placement), or NULL.
 * 0; -ENOBUFS: queue full; -EMSGSIZE: can never be placed; -EPIPE: dead. */
int rdmany_chan_post_recv(struct rdmany_chan *chan, const struct rdmany_iov *iov, int niov, uint64_t cookie,
		       void *region, size_t region_len);

/* 1: one message received, *rx filled. 0: nothing. -EPIPE: dead. */
int rdmany_chan_poll_recv(struct rdmany_chan *chan, struct rdmany_rx *rx);
/* On a dead channel: pop one posted receive. 1 with *cookie, or 0. */
int rdmany_chan_flush_recv(struct rdmany_chan *chan, uint64_t *cookie);

/* 1 when both directions are established, 0 not yet, -EPIPE dead. Drives the
 * set-up when called. */
/* A commit point for a caller that has no channel call to make: what this host's calls wrote toward its
 * peers leaves now, and what arrived is applied (a no-op where memory is written by the peer's DMA). */
void rdmany_node_commit(struct rdmany_node *node);
/* 1 when the channel is dead because the peer closed in order (its queue pair, or its whole process, with its
 * goodbye): not a loss. 0 otherwise. */
int rdmany_chan_peer_closed(const struct rdmany_chan *chan);
/* NULL, or, when the channel is dead because its peer runs another release of the library (its header's version or
 * layout word differs from this library's: docs, section 6), why, naming both values. The transport has said it in
 * one line already, once per peer process; this is for the queue pair's failure. */
const char *rdmany_chan_refused(const struct rdmany_chan *chan);
/* Receives posted on the channel and not yet completed (taken by a message, or flushed). */
unsigned long rdmany_chan_recv_posted(const struct rdmany_chan *chan);
int rdmany_chan_ready(struct rdmany_chan *chan);
/* The channel's set-up steps and the credits of the receives already posted, and nothing else: no message
 * is taken. For a caller that is not the application (which may not be calling). Same result as
 * rdmany_chan_ready. */
int rdmany_chan_settle(struct rdmany_chan *chan);
void rdmany_chan_get_stats(const struct rdmany_chan *chan, struct rdmany_stats *stats);

/* Profile (RDMANY_PROF=1): a cheap tick and its length in nanoseconds. */
uint64_t rdmany_prof_ticks(void);
double rdmany_prof_ns_per_tick(void);

/* Bench tools only: the payload mapping of the window toward the peer. */
int rdmany_chan_debug_window(struct rdmany_chan *chan, void **wc_base, size_t *wc_len, size_t *peer_area_len);
/* Bench tools only: this host's receive area for the channel's peer. */
int rdmany_chan_debug_area(struct rdmany_chan *chan, void **area, size_t *area_len, uint64_t *bus);
/* Tests only: n bytes stored at window offset off (from RDMANY_BLOCK_SIZE) of the channel's peer, through the backend
 * as the library's own stores go, whatever the peer's credits say, then committed: a peer that does not follow
 * them. 0; -EAGAIN: no window toward the peer yet; -EINVAL: outside the window. */
int rdmany_chan_debug_store(struct rdmany_chan *chan, uint64_t off, const void *src, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* RDMANY_TRANSPORT_H */
