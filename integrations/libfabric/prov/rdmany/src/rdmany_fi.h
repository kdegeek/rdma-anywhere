// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_fi.h - the libfabric provider `rdmany`: a reliable-datagram endpoint
 * (FI_EP_RDM) over the verbs API of rdma-anywhere's devices.
 *
 * The provider rides the verbs provider: every message is an IBV_WR_SEND on
 * an RC queue pair, with the small header below at the head of its payload.
 * It takes no opcode, hello bit or other number of the engine's wire. Queue
 * pairs are set up over a TCP side channel (rdmany_cm.c), since the device
 * has no connection manager yet. Tag matching, directed and multi-receive,
 * the address vector and the completion queues are libfabric's util code,
 * compiled into this plug-in from the pinned libfabric release.
 *
 * What it offers and how to run it: integrations/libfabric/README.md.
 */
#ifndef RDMANY_FI_H
#define RDMANY_FI_H

#include "config.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <netinet/in.h>

#include <rdma/fabric.h>
#include <rdma/fi_domain.h>
#include <rdma/fi_endpoint.h>
#include <rdma/fi_tagged.h>
#include <rdma/fi_errno.h>
#include <rdma/providers/fi_prov.h>
#include <rdma/providers/fi_peer.h>

#include <ofi.h>
#include <ofi_util.h>
#include <ofi_list.h>
#include <ofi_iov.h>
#include <ofi_atom.h>

#include <infiniband/verbs.h>

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the provider's header and handshake are little-endian"
#endif

#define RDFI_PROV_NAME		"rdmany"
#define RDFI_PROV_VERSION	FI_VERSION(0, 2)
#define RDFI_IOV_LIMIT		4
#define RDFI_HDR_SIZE		32
/* A send and receive buffer, header included (FI_RDMANY_BUF_SIZE, rdmany_init.c): the bounds a build clamps its own
 * to, and the bounds a peer's buf_size in a set-up message is held to (rdmany_cm.c, cm_msg_problem). */
#define RDFI_MIN_BUF		1024
#define RDFI_MAX_BUF		(16u << 20)
#define RDFI_MIN_PEER_BUF	256		/* a peer's buf_size in a set-up message, at least: room for a header
						 * and a payload, below the smallest a build sends (RDFI_MIN_BUF) */
#define RDFI_MAX_RX_DEPTH	(1u << 20)	/* a peer's rx_depth in a set-up message, at most */
#define RDFI_MAX_MSG		(1ull << 30)	/* a message's size, sent (fi_info's max_msg_size) or announced by a
						 * peer's header (rdfi_max_msg): no larger buffer is allocated for a peer */
#define RDFI_INLINE_MAX		256	/* the device's inline limit */
#define RDFI_INLINE_PAYLOAD	(RDFI_INLINE_MAX - RDFI_HDR_SIZE)
#define RDFI_INJECT_SIZE	4096
#define RDFI_TX_SIZE		1024	/* operations per endpoint */
#define RDFI_RX_SIZE		1024	/* posted receives per endpoint */
#define RDFI_TX_DESCS		64	/* registered send buffers per endpoint */
#define RDFI_SQ_DEPTH		256	/* send work requests per queue pair */
#define RDFI_MAX_CONNS		4096	/* connections per endpoint */
#define RDFI_MIN_MULTI_RECV	16384
#define RDFI_CM_TIMEOUT_MS	10000
#define RDFI_DEVNAME_MAX	32
#define RDFI_GIDS_MAX		16	/* GID table entries read from a device */
#define RDFI_CM_GIDS		4	/* GIDs offered to a peer at set-up (our devices' tables hold 4) */
#define RDFI_KEY_MAX		128	/* a cable's key, its NUL included (rdmany/cm/rcm_sys.h, RCM_KEY_MAX) */
#define RDFI_MAX_CABLES		8	/* cables offered in RDFI_CM_HELLO_MULTI for automatic link aggregation */

extern struct fi_provider rdfi_prov;
extern struct util_prov rdfi_util_prov;

/* Provider parameters. */
struct rdfi_params {
	char		*verbs_lib;	/* FI_RDMANY_VERBS_LIB */
	char		*devices;	/* FI_RDMANY_DEVICES */
	char		*addr;		/* FI_RDMANY_ADDR */
	char		*join;		/* FI_RDMANY_JOIN: "auto" (default) or "off" */
	char		*mux;		/* FI_RDMANY_MUX: "auto" (default), "on", or "off" */
	char		*mux_bin;	/* FI_RDMANY_MUX_BIN: optional path to rdmany-muxd */
	char		*mux_id;	/* FI_RDMANY_MUX_ID: optional socket scope tag */
	unsigned int	mux_port;	/* FI_RDMANY_MUX_PORT: daemon RDMA listen port (default 19488) */
	unsigned int	mux_grace_ms;	/* FI_RDMANY_MUX_GRACE_MS: idle exit timeout (default 500) */
	int		gid_index;	/* FI_RDMANY_GID_INDEX; -1: not given */
	size_t		buf_size;	/* FI_RDMANY_BUF_SIZE */
	size_t		rx_depth;	/* FI_RDMANY_RX_DEPTH */
};
extern struct rdfi_params rdfi_params;

/* ---- the verbs library, opened with dlopen (rdmany_verbs.c) ---------- */

struct rdfi_verbs {
	void *handle;
	struct ibv_device **(*get_device_list)(int *num);
	void (*free_device_list)(struct ibv_device **list);
	const char *(*get_device_name)(struct ibv_device *dev);
	struct ibv_context *(*open_device)(struct ibv_device *dev);
	int (*close_device)(struct ibv_context *ctx);
	int (*query_device)(struct ibv_context *ctx, struct ibv_device_attr *attr);
	int (*query_port)(struct ibv_context *ctx, uint8_t port, struct ibv_port_attr *attr);
	int (*query_gid)(struct ibv_context *ctx, uint8_t port, int index, union ibv_gid *gid);
	struct ibv_pd *(*alloc_pd)(struct ibv_context *ctx);
	int (*dealloc_pd)(struct ibv_pd *pd);
	struct ibv_mr *(*reg_mr)(struct ibv_pd *pd, void *addr, size_t len, int access);
	int (*dereg_mr)(struct ibv_mr *mr);
	struct ibv_cq *(*create_cq)(struct ibv_context *ctx, int cqe, void *cq_context,
				    struct ibv_comp_channel *channel, int comp_vector);
	int (*destroy_cq)(struct ibv_cq *cq);
	struct ibv_qp *(*create_qp)(struct ibv_pd *pd, struct ibv_qp_init_attr *attr);
	int (*destroy_qp)(struct ibv_qp *qp);
	int (*modify_qp)(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask);
	const char *(*wc_status_str)(enum ibv_wc_status status);
	/* which library it is, for the cable's key (rdfi_cable_key): rdma-core's libibverbs has this reader of a
	 * device's attribute (infiniband/driver.h); the engine's own verbs front has none and has rdmany_backend_shm */
	int (*read_sysfs_file)(const char *dir, const char *file, char *buf, size_t size);
	bool engine_front;
};
extern struct rdfi_verbs rdfi_v;
int rdfi_verbs_load(void);
/* The cable's key and this end's number (1 or 2) for the set-up's proof, read from the device itself; 0, or -1 with
 * why there is none (the domain is then refused). rule: "position" or "simulated". rdmany_verbs.c. */
int rdfi_cable_key(struct ibv_device *dev, struct ibv_context *ctx, char key[RDFI_KEY_MAX], uint8_t *end,
		   const char **rule, char *why, size_t wlen);
/* Whether a device has a key rule, told without opening it: fi_getinfo offers no other device. 0, or -1 with why. */
int rdfi_key_rule(struct ibv_device *dev, char *why, size_t wlen);
/* One local rdmany cable enumerated without opening or claiming any lane (rdmany_verbs.c). */
struct rdfi_cable {
	char		devname[RDFI_DEVNAME_MAX];
	char		key[RDFI_KEY_MAX];
	uint8_t		end;
};
bool rdfi_device_wanted(const char *name);
bool rdfi_auto_join_enabled(void);
int rdfi_list_cables(struct rdfi_cable *out, int max);
int rdfi_set_join_devs(struct ibv_context *ctx, const char *const *devs, int n);
void rdfi_qp_reads_status(struct ibv_qp *qp);
/* rdmanydv_qp_failure (rdmany/include/rdmanydv.h), found as rdmanydv_qp_reads_status is: why a queue pair is in the
 * error state. Its values, as rdmanydv.h has them; -1 for a verbs provider without the function. */
enum { RDFI_QP_NOT_FAILED = 0, RDFI_QP_PEER_CLOSED = 1, RDFI_QP_FAILED = 2 };
int rdfi_qp_failure(struct ibv_qp *qp);

/* ---- what travels in each SEND ---------------------------------------- */

enum {
	RDFI_OP_EAGER = 1,	/* a whole message in one SEND */
	RDFI_OP_SAR_FIRST = 2,	/* first segment of a larger message */
	RDFI_OP_SAR_NEXT = 3,	/* following segments, in order, never interleaved */
	RDFI_OP_ACK = 4,	/* delivery or match acknowledgement; ack_id names the send */
};

enum {
	RDFI_F_TAGGED = 1 << 0,
	RDFI_F_DATA = 1 << 1,		/* `data` carries remote CQ data */
	RDFI_F_ACK_DELIVERY = 1 << 2,	/* acknowledge when placed, or buffered whole */
	RDFI_F_ACK_MATCH = 1 << 3,	/* acknowledge when matched to a posted receive */
};

struct rdfi_hdr {
	uint8_t		version;	/* RDFI_WIRE_VERSION */
	uint8_t		op;
	uint16_t	flags;
	uint32_t	ack_id;		/* the sender's operation, when an ACK is asked or given */
	uint64_t	size;		/* whole message size */
	uint64_t	tag;
	uint64_t	data;
};
#define RDFI_WIRE_VERSION 1

/* ---- the set-up handshake over TCP (rdmany_cm.c) ----------------------
 *
 * Version 4, the cable proof with the client proving first (2026-12-02, Round 31b): CHALLENGE (the listener's nonce,
 * at accept, no MAC), HELLO (the client's proof of the cable's key), SPROOF (the listener's), REQUEST, REP. The keys
 * are rdfi_domain.cable_key, the connection manager's own (rdmany_verbs.c, rdfi_cable_key); every MAC names both
 * ends' nonces, and the request's and reply's fields travel under it. Fixed size per type; little-endian. A listener
 * keeps nothing but a small record per socket (a pre-session, rdmany_cm.c) until the REQUEST checks: no connection
 * slot, no queue pair. */

#define RDFI_CM_MAGIC	0x49464452u	/* "RDFI" */
#define RDFI_CM_VERSION	4		/* 2: the GIDs offered (gids); 3: the cable proof; 4: the client proves first */
enum {
	RDFI_CM_CHALLENGE = 1,
	RDFI_CM_HELLO = 2,
	RDFI_CM_SPROOF = 3,
	RDFI_CM_REQUEST = 4,
	RDFI_CM_REP = 5,
	RDFI_CM_HELLO_MULTI = 6,
	RDFI_CM_SPROOF_MULTI = 7,
};
#define RDFI_CM_NONCE	16
#define RDFI_CM_TAG	16		/* an HMAC-SHA256 cut to its first 16 bytes */
#define RDFI_CM_PRESESSIONS		64	/* unproven set-ups a listener holds at most, in total */
#define RDFI_CM_PRESESSIONS_PER_SOURCE	8	/* ... and from one source address */
#define RDFI_CM_PROOF_MS		2000	/* from accept to a whole REQUEST; the client's exchange: RDFI_CM_TIMEOUT_MS */
#define RDFI_LISTEN_BACKLOG		128	/* the set-up listener's (rdmany_ep.c); the most accepted in one pass */

/* magic, version and type first in every version: a peer of another one is told apart from its first 8 bytes */
struct rdfi_cm_hdr {
	uint32_t	magic;
	uint16_t	version;
	uint16_t	type;
};

/* CHALLENGE, sent by the listener at accept: its nonce and its end of the cable (1 or 2). No MAC: a host that only
 * reaches the listener gets nothing computed under the key. */
struct rdfi_cm_challenge {
	struct rdfi_cm_hdr hdr;
	uint8_t		nonce_s[RDFI_CM_NONCE];
	uint8_t		end_s;
	uint8_t		reserved[7];
};

/* HELLO: the client's nonce, its end, its flags (0 in this version; they go into tag_c, so that a later meaning of
 * them is covered already) and its proof of the key over both nonces and both ends (tag_c, rdmany_cm.c). No field of
 * its request. */
struct rdfi_cm_hello {
	struct rdfi_cm_hdr hdr;
	uint8_t		nonce_c[RDFI_CM_NONCE];
	uint8_t		end_c;
	uint8_t		flags;
	uint8_t		reserved[6];
	uint8_t		tag_c[RDFI_CM_TAG];
};

/* SPROOF: the listener's proof of the key (proof_s), sent only once the client's has checked */
struct rdfi_cm_sproof {
	struct rdfi_cm_hdr hdr;
	uint8_t		proof_s[RDFI_CM_TAG];
};

/* One cable entry inside RDFI_CM_HELLO_MULTI: salted HMAC tag over both nonces and this cable's end/flags. */
struct rdfi_cm_cable_tag {
	uint8_t		end_c;
	uint8_t		reserved[7];
	uint8_t		tag[RDFI_CM_TAG];
};

/* HELLO_MULTI: sent by a multi-cable client with auto-join enabled; proves every local cable in one shot. */
struct rdfi_cm_hello_multi {
	struct rdfi_cm_hdr	hdr;
	uint8_t			nonce_c[RDFI_CM_NONCE];
	uint8_t			flags;
	uint8_t			count;
	uint8_t			reserved[6];
	struct rdfi_cm_cable_tag entries[RDFI_MAX_CABLES];
};

/* SPROOF_MULTI: sent by the listener only when >= 1 cables matched; match_mask selects client entries[]. */
struct rdfi_cm_sproof_multi {
	struct rdfi_cm_hdr	hdr;
	uint32_t		match_mask;
	uint32_t		reserved;
	uint8_t			proof_s[RDFI_CM_TAG];
};

#define RDFI_WIRE_AF_INET	2	/* wire family for IPv4 (never OS struct sockaddr_in: macOS carries sin_len) */

/* The fields of a request or a reply: version 2's message after its header, with explicit wire address fields. */
struct rdfi_cm_body {
	int32_t		status;		/* reply: 0, or a positive errno */
	uint32_t	qpn;
	uint32_t	buf_size;
	uint32_t	rx_depth;
	uint64_t	ep_id;
	uint8_t		gid[16];	/* the GID this end sends from */
	uint16_t	name_family;	/* RDFI_WIRE_AF_INET, little-endian */
	uint16_t	name_port;	/* network byte order */
	uint32_t	name_addr;	/* network byte order (IPv4) */
	uint8_t		name_zero[8];
	char		dev[RDFI_DEVNAME_MAX];
	uint32_t	ngids;		/* entries of gids that hold one */
	uint32_t	reserved;
	uint8_t		gids[RDFI_CM_GIDS][16];	/* the GIDs the peer may name this end by, in this end's order:
						 * the peer takes the first that is not one of its own device's */
};

/* REQUEST (mac: mac_c, over the request's body) and REP (mac: mac_s, over the reply's body) */
struct rdfi_cm_signed {
	struct rdfi_cm_hdr hdr;
	uint8_t		mac[RDFI_CM_TAG];
	struct rdfi_cm_body body;
};

_Static_assert(sizeof(struct rdfi_cm_hdr) == 8, "set-up header");
_Static_assert(sizeof(struct rdfi_cm_challenge) == 32, "set-up CHALLENGE");
_Static_assert(sizeof(struct rdfi_cm_hello) == 48, "set-up HELLO");
_Static_assert(sizeof(struct rdfi_cm_sproof) == 24, "set-up SPROOF");
_Static_assert(sizeof(struct rdfi_cm_cable_tag) == 24, "set-up HELLO_MULTI entry");
_Static_assert(sizeof(struct rdfi_cm_hello_multi) == 224, "set-up HELLO_MULTI");
_Static_assert(sizeof(struct rdfi_cm_sproof_multi) == 32, "set-up SPROOF_MULTI");
_Static_assert(sizeof(struct rdfi_cm_body) == 160, "set-up body: version 2's 168 bytes less the header");
_Static_assert(offsetof(struct rdfi_cm_body, name_family) == 40, "set-up body wire address offset");
_Static_assert(offsetof(struct rdfi_cm_body, name_addr) == 44, "set-up body wire IPv4 offset");
_Static_assert(sizeof(struct rdfi_cm_signed) == 184, "set-up REQUEST and REP");

/* ---- objects ----------------------------------------------------------- */

struct rdfi_mux_domain;
struct rdfi_mux_ep;

#define RDFI_JOIN_MAX		4	/* matches RDMANY_JOIN_MAX in rdmany_join.h */

struct rdfi_domain {
	struct util_domain	util;
	struct rdfi_mux_domain	*mux;		/* non-NULL when domain rides rdmany-muxd */
	struct ibv_context	*ctx;
	struct ibv_pd		*pd;
	struct ibv_device_attr	dattr;
	union ibv_gid		gid;		/* the GID it sends from, at gid_index */
	int			gid_index;
	union ibv_gid		gids[RDFI_GIDS_MAX];	/* its device's GID table, the entries that hold one */
	int			ngids;
	union ibv_gid		offer[RDFI_CM_GIDS];	/* what it offers a peer at set-up (rdfi_cm_msg.gids) */
	int			noffer;
	char			devname[RDFI_DEVNAME_MAX];
	bool			have_designated;
	struct in_addr		designated;	/* first designated address of the device */
	char			cable_key[RDFI_KEY_MAX];	/* the set-up's proof key (rdfi_cable_key) */
	uint8_t			cable_end;	/* this end of the cable: 1 or 2 */
	pthread_mutex_t		bound_lock;	/* protects bound_* once the context has bound */
	bool			bound_locked;
	int			bound_ncables;
	struct rdfi_cable	bound_cables[RDFI_JOIN_MAX];
};

struct rdfi_ep;

/* Where a connection's set-up is, on the set-up thread's side. A listener's side has no connection before the
 * REQUEST checks (its pre-sessions, rdmany_cm.c); it then answers at once and is ESTABLISHED. */
enum rdfi_cm_state {
	RDFI_CM_IDLE,
	RDFI_CM_DIALING,
	RDFI_CM_WAIT_CHALLENGE,
	RDFI_CM_WAIT_SPROOF,
	RDFI_CM_WAIT_REP,
	RDFI_CM_ESTABLISHED,
};

enum rdfi_conn_state {
	RDFI_C_CONNECTING,	/* handshake under way */
	RDFI_C_UP,
	RDFI_C_DOWN,		/* failed or closed: nothing more is sent */
};

/* A send buffer registered with the device; a work request's wr_id names it
 * by index and generation, never by pointer. */
struct rdfi_desc {
	struct dlist_entry	entry;
	uint32_t		idx;
	uint32_t		gen;
	struct rdfi_tx_op	*op;		/* NULL for an ACK */
	struct rdfi_conn	*conn;
	uint8_t			*buf;
};

/* One libfabric send operation. */
struct rdfi_tx_op {
	struct dlist_entry	entry;		/* conn->txq, then conn->active */
	struct rdfi_conn	*conn;
	uint32_t		idx;
	uint32_t		gen;
	void			*context;
	uint64_t		flags;		/* what the completion reports, and FI_* request flags */
	uint64_t		tag;
	uint64_t		data;
	struct iovec		iov[RDFI_IOV_LIMIT];
	size_t			iov_count;
	size_t			size;
	size_t			posted;		/* payload bytes handed to the device */
	uint32_t		segs_out;	/* work requests posted, not completed */
	uint16_t		hdr_flags;
	bool			started;	/* first segment posted */
	bool			ack_wait;	/* an ACK is awaited */
	bool			in_use;
	bool			reported;	/* its success completion is written */
	int			err;		/* positive FI_ errno */
	int			prov_errno;
	void			*inject_buf;	/* an owned copy, for FI_INJECT */
	uint8_t			inline_copy[RDFI_INLINE_PAYLOAD];
};

/* A message that arrived before its receive was posted. */
struct rdfi_unexp {
	struct rdfi_ep		*ep;
	struct fi_peer_rx_entry	*entry;		/* queued in the util SRX */
	struct rdfi_conn	*conn;		/* where it came from (NULL: self) */
	uint32_t		conn_gen;
	uint32_t		conn_idx;	/* its connection's slot: looked at before the connection is (unexp_conn) */
	fi_addr_t		src;		/* resolved when known */
	uint8_t			*buf;
	size_t			size;
	size_t			received;
	uint64_t		tag;
	uint64_t		data;
	uint16_t		hdr_flags;
	uint32_t		ack_id;
	bool			complete;
	bool			failed;
	bool			discarded;
	bool			nomem;		/* its buffer could not be allocated: its segments are dropped, and
						 * the receive that matches it fails with FI_ENOMEM */
	struct fi_peer_rx_entry	*matched;	/* a receive was posted while segments still came */
};

/* What a connection is in the middle of receiving. */
struct rdfi_rx_cur {
	bool			active;
	struct fi_peer_rx_entry	*entry;		/* matched: writing into the application's buffer */
	struct rdfi_unexp	*unexp;		/* unexpected: writing into our buffer */
	size_t			offset;
	size_t			size;
	size_t			posted_len;
	uint64_t		tag;
	uint64_t		data;
	uint16_t		hdr_flags;
	uint32_t		ack_id;
};

struct rdfi_conn {
	struct rdfi_ep		*ep;
	uint32_t		idx;
	uint32_t		gen;
	ofi_atomic32_t		ref;		/* the application side and the set-up thread */
	enum rdfi_conn_state	state;
	bool			initiator;
	/* the listener's retry (conn_try_rebind): what its binding was made toward, when, and whether anything
	 * ever succeeded or was sent on it */
	uint32_t		peer_qpn;
	uint8_t			peer_gid[16];
	uint64_t		setup_ms;
	bool			ever_ok;
	bool			ever_sent;
	uint8_t			rebinds;
	bool			adopted;	/* known to the application side's tables */
	bool			torn;		/* down: nothing of its queue pair is taken any more; read and written
						 * atomically (rdfi_conn_torn): the set-up thread writes it while the
						 * application side's progress reads it (the thread sanitizer, 2026-12-02) */
	bool			idle;		/* a duplicate toward the same peer endpoint: no new sends */
	struct rdfi_conn	*hold_for;	/* sends wait until this duplicate's own have completed */
	int			err;		/* why it went down (positive FI_ errno) */
	bool			link_failed;	/* down for a link failure, not the peer's orderly close (wc_failure) */
	struct dlist_entry	list_entry;	/* ep->conn_list */

	/* who it is */
	struct sockaddr_in	peer_name;	/* the peer's own name (or the address dialled, until the reply) */
	uint64_t		peer_id;
	fi_addr_t		fi_addr;	/* in the endpoint's AV, or FI_ADDR_UNSPEC */
	uint32_t		av_gen;		/* the AV generation fi_addr was looked up in */

	/* the queue pair */
	struct ibv_qp		*qp;
	struct ibv_mr		*rx_mr;
	uint8_t			*rx_slab;
	uint32_t		rx_depth;
	size_t			rx_buf_size;
	size_t			seg_size;	/* SEND size toward the peer, header included */
	uint32_t		sq_out;		/* work requests outstanding */
	struct dlist_entry	txq;		/* operations not fully posted */
	struct dlist_entry	active;		/* operations fully posted, not complete */
	uint32_t		*acks;		/* ACKs waiting for room in the send queue */
	size_t			nacks, acks_cap;
	struct rdfi_rx_cur	rx;

	/* the set-up thread's side */
	int			sock;
	union {					/* the message being read: CHALLENGE, SPROOF, SPROOF_MULTI or REP */
		struct rdfi_cm_hdr		hdr;
		struct rdfi_cm_challenge	ch;
		struct rdfi_cm_sproof		sp;
		struct rdfi_cm_sproof_multi	spm;
		struct rdfi_cm_signed		sg;
		uint8_t				raw[sizeof(struct rdfi_cm_signed)];
	} cm_in;
	struct rdfi_cm_body	cm_body;	/* a listener's: the proven request */
	uint8_t			nonce_c[RDFI_CM_NONCE];
	uint8_t			nonce_s[RDFI_CM_NONCE];
	uint8_t			end_peer;	/* the far end's number, from its HELLO or CHALLENGE */
	uint8_t			end_self;	/* this end's number on canonical first matched cable */
	bool			multi;		/* client sent HELLO_MULTI and expects SPROOF_MULTI */
	char			session_key[RDFI_KEY_MAX]; /* K_0 (single) or K_join (multi-cable) */
	struct rdfi_cable	multi_cables[RDFI_MAX_CABLES];
	int			multi_ncables;
	struct rdfi_cable	matched_cables[RDFI_JOIN_MAX];
	int			matched_n;
	bool			request_sent;	/* a testing build's early REQUEST went (FI_RDMANY_TEST_EARLY_REQUEST) */
	size_t			cm_have;
	enum rdfi_cm_state	cm_state;
	uint64_t		cm_deadline_ms;
	struct dlist_entry	cm_entry;	/* the thread's sessions; once dead, ep->cm_dead */
	bool			cm_in_thread;
};

/* What the set-up thread hands to the application side, and back. */
enum rdfi_cm_event_type {
	RDFI_EV_UP,		/* an initiated connection is up */
	RDFI_EV_NEW,		/* an accepted connection is up */
	RDFI_EV_FAILED,		/* set-up failed */
	RDFI_EV_CLOSED,		/* the peer's socket closed */
	RDFI_REQ_DIAL,		/* application to thread: set this connection up */
	RDFI_REQ_CLOSE,		/* application to thread: destroy its queue pair, forget its socket */
	RDFI_REQ_REBIND,	/* application to thread: reset its queue pair and bind it again (rdfi_conn_rebind_qp) */
	RDFI_EV_REBOUND,	/* thread to application: the binding again is done (err 0) or failed */
};

struct rdfi_cm_event {
	struct dlist_entry	entry;
	enum rdfi_cm_event_type	type;
	struct rdfi_conn	*conn;
	int			err;
};

struct rdfi_ep {
	struct util_ep		util_ep;
	struct rdfi_domain	*domain;
	struct rdfi_mux_ep	*mux;		/* non-NULL when endpoint rides rdmany-muxd */
	struct fid_ep		*srx_ep;	/* util SRX context: matching */
	struct fid_peer_srx	*srx;
	struct fi_info		*info;
	uint64_t		ep_id;
	size_t			buf_size;
	size_t			rx_depth;
	size_t			min_multi_recv;

	/* verbs */
	struct ibv_cq		*scq;
	struct ibv_cq		*rcq;
	struct ibv_mr		*tx_mr;
	uint8_t			*tx_slab;
	struct rdfi_desc	*descs;
	struct dlist_entry	free_descs;
	size_t			sq_total;	/* send work requests outstanding on the endpoint */

	/* operations */
	struct rdfi_tx_op	*ops;
	struct dlist_entry	free_ops;

	/* connections */
	struct rdfi_conn	**conns;	/* by index; fixed capacity, never reallocated */
	uint32_t		*conn_gens;
	pthread_mutex_t		conn_lock;	/* slot allocation only */
	struct dlist_entry	conn_list;	/* adopted connections */
	struct rdfi_conn	**av_conn;	/* fi_addr -> connection used to send there */
	int			*av_fail;	/* fi_addr -> why its set-up failed (FI_ errno), until an AV remove */
	size_t			av_conn_cap;
	ofi_atomic32_t		av_gen;		/* bumped by AV inserts and removes */

	/* name and side channel */
	struct sockaddr_in	name;
	int			listen_fd;
	bool			enabled;

	/* the set-up thread */
	pthread_t		cm_thread;
	bool			cm_running;
	int			cm_wake[2];
	pthread_mutex_t		cm_lock;
	struct dlist_entry	cm_requests;	/* rdfi_cm_event: RDFI_REQ_* */
	struct dlist_entry	cm_events;	/* rdfi_cm_event: RDFI_EV_* */
	struct dlist_entry	cm_sessions;	/* the thread's own list of connections with a socket */
	struct dlist_entry	cm_pres;	/* the thread's own: unproven incoming set-ups, oldest first */
	struct dlist_entry	cm_dead;	/* under cm_lock: connections whose last reference the set-up thread
						 * dropped, freed by the application side (rdfi_conn_reap) */
	unsigned int		cm_npres;
	ofi_atomic32_t		cm_pending;
	bool			cm_stop;	/* set by rdfi_cm_stop, read by the set-up thread: atomic accesses only */
};

/* ---- functions ---------------------------------------------------------- */

int rdfi_getinfo(uint32_t version, const char *node, const char *service,
		 uint64_t flags, const struct fi_info *hints, struct fi_info **info);
int rdfi_fabric(struct fi_fabric_attr *attr, struct fid_fabric **fabric, void *context);
int rdfi_domain_open(struct fid_fabric *fabric, struct fi_info *info,
		     struct fid_domain **domain, void *context);
int rdfi_endpoint(struct fid_domain *domain, struct fi_info *info,
		  struct fid_ep **ep, void *context);
int rdfi_av_open(struct fid_domain *domain, struct fi_av_attr *attr,
		 struct fid_av **av, void *context);

/* rdmany_mux_client.c */
enum rdfi_mux_decision {
	RDFI_MUX_DEC_OFF = 0,
	RDFI_MUX_DEC_ON = 1,
	RDFI_MUX_DEC_AUTO = 2,
};
enum rdfi_mux_decision rdfi_mux_mode(void);
int rdfi_mux_try_existing_domain(struct rdfi_domain *d);
int rdfi_mux_domain_open(struct rdfi_domain *d);
void rdfi_mux_domain_close(struct rdfi_domain *d);
int rdfi_mux_endpoint(struct fid_domain *domain, struct fi_info *info,
		      struct fid_ep **ep, void *context);
void rdfi_mux_ep_av_changed(struct rdfi_ep *ep, bool removed);

/* rdmany_cm.c */
int rdfi_cm_start(struct rdfi_ep *ep);
void rdfi_cm_stop(struct rdfi_ep *ep);
int rdfi_cm_connect(struct rdfi_ep *ep, struct rdfi_conn *conn);
int rdfi_cm_close(struct rdfi_ep *ep, struct rdfi_conn *conn);
int rdfi_cm_rebind(struct rdfi_ep *ep, struct rdfi_conn *conn);
int rdfi_conn_rebind_qp(struct rdfi_conn *conn);
/* The listener's retry: a connection this end accepted whose queue pair fails while nothing on it has completed
 * successfully and nothing was posted to send on it, within the link's keep-alive time (5 periods of 200 ms by
 * default), is reset and bound again toward the same peer queue pair, at most RDFI_REBIND_MAX times. It is the returning client whose hello this end's link took after
 * its binding (the binding fell in the earlier process's session and died when the hello came). */
#define RDFI_REBIND_MS	1000
#define RDFI_REBIND_MAX	1
struct rdfi_conn *rdfi_conn_alloc(struct rdfi_ep *ep);
void rdfi_conn_put(struct rdfi_conn *conn);
/* The connections whose last reference the set-up thread dropped, freed: by the application side, under the
 * endpoint's lock, where progress reads ep->conns[] (process_cm_events), and at the endpoint's close. */
void rdfi_conn_reap(struct rdfi_ep *ep);
static inline bool rdfi_conn_torn(const struct rdfi_conn *c)
{
	return __atomic_load_n(&c->torn, __ATOMIC_ACQUIRE);
}
void rdfi_conn_destroy_qp(struct rdfi_conn *conn);

/* rdmany_ep.c: a testing build's switches (RDFI_TESTING): FI_RDMANY_TEST_NO_SETUP_CHECK=1 takes a peer's buf_size
 * from the set-up as before 2026-12-01 (clamped from above only), FI_RDMANY_TEST_NO_ROOM_GUARD=1 drops the send
 * path's own guard; both: the old behaviour (tests/run-setup-rows.sh, its runs that must fail). */
bool rdfi_test_no_setup_check(void);
bool rdfi_test_no_room_guard(void);
/* FI_RDMANY_TEST_ANNOUNCE_BUF_SIZE=<n> (RDFI_TESTING): the buf_size this end announces in its set-up messages, in
 * place of its own, for a peer the tests want to see a small one; 0 when not set. */
uint32_t rdfi_test_announce_buf(void);
/* FI_RDMANY_TEST_NO_PEER_CHECK=1: a set-up message's name is not held to the address it came from (the check's
 * must-fail). FI_RDMANY_TEST_ANNOUNCE_ADDR=<IPv4>: this end's set-up messages name that address (a peer that names
 * another host); 0 when unset. */
bool rdfi_test_no_peer_check(void);
/* FI_RDMANY_TEST_NO_SRC_BIND=1: a set-up is dialled from whatever source address the route gives, as before
 * 2026-12-02 (the source binding's must-fail). */
bool rdfi_test_no_src_bind(void);
uint32_t rdfi_test_announce_addr(void);
/* The cable proof's (rdmany_cm.c, rdmany_verbs.c; tests/run-proof-rows.sh). Must-fails: FI_RDMANY_TEST_NO_PROOF=1, a
 * listener takes a HELLO whatever its tag_c; FI_RDMANY_TEST_NO_SERVER_PROOF=1, a client takes a SPROOF whatever its
 * proof_s; FI_RDMANY_TEST_NO_REPLY_MAC=1, a client takes a REP whatever its mac_s; FI_RDMANY_TEST_NO_PRESESSION_CAP=1,
 * no cap on unproven set-ups, in total or per source; FI_RDMANY_TEST_KEY_ALTER=1, the cable's key with its first
 * separator ('|' or ':') made '/' (another cable's key; the key equality row's must-fail). For rows:
 * FI_RDMANY_TEST_PRINT_KEY=1 prints the device's key at domain open; FI_RDMANY_TEST_HIDE_POSITION=1 reads the
 * attribute `position-hidden` in place of `position` (a device whose `position` cannot be read);
 * FI_RDMANY_TEST_RANDOM_FAIL=1 fails getrandom, =2 every random source. FI_RDMANY_TEST_GETINFO_ALL=1: fi_getinfo
 * offers every device, a key rule or not, as before (S2's must-fail). FI_RDMANY_TEST_POSITION_DIR=<dir>: the
 * `position` rule reads <dir>/position, through the same reader, in place of the device's (S1's rows);
 * FI_RDMANY_TEST_NO_UUID_CHECK=1: an all-zero or repeated domain UUID is taken, as before (S1's must-fail).
 * FI_RDMANY_TEST_PASS_DELAY_MS=<n>: the set-up thread sleeps n ms in every pass, as a loaded thread does (S3's rows);
 * FI_RDMANY_TEST_ACCEPT_ONE=1: one accept per pass, as before (S3's must-fail). FI_RDMANY_TEST_ONE_LIMITER=1: the
 * listener's lines share one rate limiter, as before, in place of one per cause (S5's must-fail).
 * FI_RDMANY_TEST_PROOF_DELAY_MS=<n>: a client's set-up thread sleeps n ms between the listener's proof (SPROOF) and
 * its REQUEST (S8). FI_RDMANY_TEST_EVICT_OLDEST=1: at the total, the oldest unproven set-up overall is given up (M3's
 * must-fail); FI_RDMANY_TEST_EVICT_NO_STATE=1: the oldest of the source that holds the most set-ups of any state,
 * whatever its state, as version 3 did (M1's must-fail). Version 4's: FI_RDMANY_TEST_NO_REQUEST_MAC=1, a listener takes a REQUEST whatever its mac_c; FI_RDMANY_TEST_EARLY_REQUEST=1,
 * a client sends its REQUEST with its HELLO, before the listener has proved the key; FI_RDMANY_TEST_SECOND_GUESS=1, a
 * listener keeps the socket of a HELLO whose tag failed and reads another HELLO on it. */
bool rdfi_test_no_proof(void);
bool rdfi_test_no_server_proof(void);
bool rdfi_test_no_reply_mac(void);
bool rdfi_test_no_presession_cap(void);
bool rdfi_test_key_alter(void);
bool rdfi_test_print_key(void);
bool rdfi_test_hide_position(void);
int rdfi_test_random_fail(void);
bool rdfi_test_getinfo_all(void);
const char *rdfi_test_position_dir(void);
bool rdfi_test_no_uuid_check(void);
unsigned int rdfi_test_pass_delay_ms(void);
bool rdfi_test_accept_one(void);
bool rdfi_test_one_limiter(void);
unsigned int rdfi_test_proof_delay_ms(void);
bool rdfi_test_evict_oldest(void);
bool rdfi_test_evict_no_state(void);
bool rdfi_test_no_request_mac(void);
bool rdfi_test_early_request(void);
bool rdfi_test_second_guess(void);
/* The thread sanitizer's pass (2026-12-02), each restoring one teardown as it was, for its must-fail:
 * FI_RDMANY_TEST_THREAD_FREE=1, the set-up thread frees a connection whose last reference it drops;
 * FI_RDMANY_TEST_PLAIN_SLOT=1, a slot of ep->conns[] is written plainly; FI_RDMANY_TEST_PLAIN_TORN=1, the queue pair's
 * destroy writes torn plainly. FI_RDMANY_TEST_TORN_NAP_MS=<n>: progress naps n ms, once per process, at the first
 * completion it skips for a torn connection, having read that connection: the set-up thread's teardown of it runs in
 * that window, so a teardown that touches the connection there is seen whatever the timing. */
bool rdfi_test_thread_free(void);
void rdfi_test_torn_nap(void);
bool rdfi_test_plain_slot(void);
bool rdfi_test_plain_torn(void);
/* The largest message (RDFI_MAX_MSG; FI_RDMANY_TEST_MAX_MSG=<n> in a testing build). */
uint64_t rdfi_max_msg(void);

/* rdmany_ep.c, for rdmany_cm.c */
void rdfi_ep_cm_event(struct rdfi_ep *ep, enum rdfi_cm_event_type type,
		      struct rdfi_conn *conn, int err);
int rdfi_conn_setup_qp(struct rdfi_conn *conn);
int rdfi_conn_connect_qp(struct rdfi_conn *conn, uint32_t qpn, const uint8_t gid[16]);
void rdfi_ep_av_changed(struct rdfi_ep *ep, bool removed);

static inline uint64_t rdfi_wrid_rx(const struct rdfi_conn *c, uint32_t buf)
{
	return ((uint64_t)c->gen << 40) | ((uint64_t)c->idx << 20) | buf;
}

static inline uint64_t rdfi_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

#define RDFI_WARN(subsys, ...) FI_WARN(&rdfi_prov, subsys, __VA_ARGS__)
#define RDFI_INFO(subsys, ...) FI_INFO(&rdfi_prov, subsys, __VA_ARGS__)
#define RDFI_DBG(subsys, ...) FI_DBG(&rdfi_prov, subsys, __VA_ARGS__)

#endif /* RDMANY_FI_H */
