// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_mux.h - shared wire, control, and lock-free SPSC shared-memory ring
 * definitions for the pure-userspace multi-rank MPI cable mux (rdmany-ofi-mux).
 *
 * Self-contained (no internal libfabric headers required) so it is included by
 * both librdmany-fi.so (rdmany_mux_client.c) and the standalone helper daemon
 * rdmany-muxd (rdmany_muxd.c). Portable across Linux and macOS (Darwin).
 */
#ifndef RDMANY_MUX_H
#define RDMANY_MUX_H

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/*
 * Wire format: all multi-byte integers in control/record headers except
 * network-byte-order IPv4/port fields (src_ip, dst_ip, src_vport, dst_vport,
 * host_ip, assigned_vport, mux_port, req_vport) are little-endian, matching
 * rdmany's x86-64/arm64 libfabric wire format.
 */
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__)
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,
	       "rdmany mux wire format requires a little-endian host");
#endif

/* Provider-private fi_getopt(FI_OPT_ENDPOINT) for rdmany-muxd peer auth. */
#define RDFI_OPT_CONNECTED_PEERS	0x52444d01

#define RDFI_MUX_CTRL_MAGIC	0x58554D52u	/* "RMUX" */
#define RDFI_MUX_REC_MAGIC	0x4352584Du	/* "MXRC" */
#define RDFI_MUX_VERSION	1u

#define RDFI_MUX_DEFAULT_PORT		19488u
#define RDFI_MUX_DEFAULT_GRACE_MS	500u
#define RDFI_MUX_MAX_CLIENTS		256u
/*
 * Chunk payload size: 60 KiB + 64 B header = 61504 B, which fits cleanly in a
 * single default 64 KiB rdmany eager SEND (65536 - 32 = 65504 B) on the cable.
 */
#define RDFI_MUX_CHUNK_MAX		61440u
#define RDFI_MUX_RING_SIZE		(2u << 20)	/* 2 MiB per direction, power of 2 */
#define RDFI_MUX_RING_MASK		(RDFI_MUX_RING_SIZE - 1u)
#define RDFI_MUX_OVERFLOW_MAX_BYTES	(32u << 20)	/* 32 MiB cap per frozen/slow client */

#define RDFI_MUX_VPORT_MIN		20000u
#define RDFI_MUX_VPORT_MAX		60000u

/* Message flags in rdfi_mux_hdr.flags (match RDFI_F_* in rdmany_fi.h). */
enum {
	RDFI_MUX_F_TAGGED	= 1u << 0,
	RDFI_MUX_F_DATA		= 1u << 1,
	RDFI_MUX_F_ACK_DELIVERY	= 1u << 2,
	RDFI_MUX_F_ACK_MATCH	= 1u << 3,
};

enum rdfi_mux_hello_kind {
	RDFI_MUX_HELLO_DOMAIN	= 1,	/* domain hold + discover host_ip / mux_port */
	RDFI_MUX_HELLO_EP	= 2,	/* register virtual endpoint + allocate SHM rings */
};

struct rdfi_mux_hello {
	uint32_t	magic;		/* RDFI_MUX_CTRL_MAGIC */
	uint16_t	version;	/* RDFI_MUX_VERSION */
	uint16_t	kind;		/* enum rdfi_mux_hello_kind */
	uint16_t	req_vport;	/* requested vport (network byte order), or 0 for ephemeral */
	uint16_t	reserved0;
	uint32_t	pid;		/* client PID (diagnostics) */
};

struct rdfi_mux_reply {
	uint32_t	magic;		/* RDFI_MUX_CTRL_MAGIC */
	uint16_t	version;	/* RDFI_MUX_VERSION */
	uint16_t	reserved0;
	int32_t		status;		/* 0 on success, or positive errno */
	uint32_t	host_ip;	/* daemon's bound IPv4 (network byte order) */
	uint16_t	assigned_vport;	/* assigned vport (network byte order) */
	uint16_t	mux_port;	/* daemon's real rdmany TCP port (network byte order) */
	uint32_t	ring_size;	/* per-direction SHM ring byte size */
	uint32_t	client_id;	/* slot index */
	uint32_t	reserved1;
};

_Static_assert(sizeof(struct rdfi_mux_hello) == 16, "mux hello size");
_Static_assert(sizeof(struct rdfi_mux_reply) == 32, "mux reply size");

enum rdfi_mux_rec_type {
	RDFI_MUX_REC_EAGER	= 1,	/* complete message in one record */
	RDFI_MUX_REC_FIRST	= 2,	/* first chunk of a multi-chunk message */
	RDFI_MUX_REC_NEXT	= 3,	/* subsequent chunk of a multi-chunk message */
	RDFI_MUX_REC_ACK	= 4,	/* delivery/match acknowledgement */
	RDFI_MUX_REC_PEER_ERR	= 5,	/* peer/link error (ack_id = enum rdfi_mux_wire_err) */
	RDFI_MUX_REC_PAD	= 6,	/* SHM ring wrap-around padding sentinel (never sent on cable) */
	RDFI_MUX_REC_PEER_REG	= 7,	/* local client->daemon AV peer host IP hint (never sent on cable) */
};

/*
 * Portable wire error codes carried in RDFI_MUX_REC_PEER_ERR.ack_id so
 * Linux and macOS daemons never leak OS-dependent errno values over the cable.
 */
enum rdfi_mux_wire_err {
	RDFI_MUX_ERR_IO		= 1,
	RDFI_MUX_ERR_CONNRESET	= 2,
	RDFI_MUX_ERR_CONNREFUSED = 3,
	RDFI_MUX_ERR_NOMEM	= 4,
	RDFI_MUX_ERR_NOBUFS	= 5,
	RDFI_MUX_ERR_HOSTUNREACH = 6,
	RDFI_MUX_ERR_TIMEDOUT	= 7,
	RDFI_MUX_ERR_PROTO	= 8,
};

static inline uint32_t rdfi_mux_errno_to_wire(int err)
{
	if (err < 0)
		err = -err;
	switch (err) {
	case ECONNRESET:	return RDFI_MUX_ERR_CONNRESET;
	case ECONNREFUSED:	return RDFI_MUX_ERR_CONNREFUSED;
	case ENOMEM:		return RDFI_MUX_ERR_NOMEM;
	case ENOBUFS:		return RDFI_MUX_ERR_NOBUFS;
	case EHOSTUNREACH:	return RDFI_MUX_ERR_HOSTUNREACH;
	case ETIMEDOUT:		return RDFI_MUX_ERR_TIMEDOUT;
	case EPROTO:		return RDFI_MUX_ERR_PROTO;
	default:		return RDFI_MUX_ERR_IO;
	}
}

static inline int rdfi_mux_wire_to_errno(uint32_t werr)
{
	switch (werr) {
	case RDFI_MUX_ERR_CONNRESET:	return ECONNRESET;
	case RDFI_MUX_ERR_CONNREFUSED:	return ECONNREFUSED;
	case RDFI_MUX_ERR_NOMEM:	return ENOMEM;
	case RDFI_MUX_ERR_NOBUFS:	return ENOBUFS;
	case RDFI_MUX_ERR_HOSTUNREACH:	return EHOSTUNREACH;
	case RDFI_MUX_ERR_TIMEDOUT:	return ETIMEDOUT;
	case RDFI_MUX_ERR_PROTO:	return EPROTO;
	default:			return EIO;
	}
}

/*
 * 64-byte cache-line-aligned record header used identically inside SPSC SHM
 * rings and on the inter-host rdmany RDMA link.
 */
struct rdfi_mux_hdr {
	uint32_t	magic;		/* RDFI_MUX_REC_MAGIC */
	uint8_t		type;		/* enum rdfi_mux_rec_type */
	uint8_t		reserved0;
	uint16_t	flags;		/* RDFI_MUX_F_* */
	uint32_t	src_ip;		/* IPv4 network byte order */
	uint16_t	src_vport;	/* network byte order */
	uint16_t	dst_vport;	/* network byte order */
	uint32_t	dst_ip;		/* IPv4 network byte order */
	uint32_t	payload_len;	/* bytes following this header (0..RDFI_MUX_CHUNK_MAX) */
	uint32_t	msg_id;		/* sender per-message ID for multi-chunk reassembly */
	uint32_t	ack_id;		/* op_id for ACK, or positive FI_ errno for PEER_ERR */
	uint64_t	total_size;	/* total message size */
	uint64_t	tag;		/* FI_TAGGED tag */
	uint64_t	data;		/* FI_REMOTE_CQ_DATA */
	uint64_t	offset;		/* byte offset of this chunk within total_size */
};

_Static_assert(sizeof(struct rdfi_mux_hdr) == 64, "mux record header must be 64 bytes");

/*
 * Per-client anonymous SHM layout (unlinked immediately after shm_open).
 * Each SPSC direction has its producer head and consumer tail on separate
 * 64-byte cache lines to eliminate false sharing.
 */
struct rdfi_mux_shm_ctrl {
	uint32_t	magic;
	uint32_t	version;
	uint32_t	ring_size;
	uint32_t	daemon_sleeping;	/* atomic: 1 while daemon is blocked in poll() */
	uint32_t	daemon_dead;		/* atomic: 1 when daemon is shutting down */
	uint32_t	client_closed;		/* atomic: 1 when client closed cleanly */
	uint8_t		pad0[40];

	uint64_t	c2d_head;		/* written by client, read by daemon */
	uint8_t		pad1[56];
	uint64_t	c2d_tail;		/* written by daemon, read by client */
	uint8_t		pad2[56];

	uint64_t	d2c_head;		/* written by daemon, read by client */
	uint8_t		pad3[56];
	uint64_t	d2c_tail;		/* written by client, read by daemon */
	uint8_t		pad4[56];
};

_Static_assert(sizeof(struct rdfi_mux_shm_ctrl) == 320, "mux shm ctrl cache-line layout");

struct rdfi_mux_shm {
	struct rdfi_mux_shm_ctrl	ctrl;
	uint8_t				pad_align[4096 - sizeof(struct rdfi_mux_shm_ctrl)];
	uint8_t				c2d_buf[RDFI_MUX_RING_SIZE];
	uint8_t				d2c_buf[RDFI_MUX_RING_SIZE];
};

_Static_assert((offsetof(struct rdfi_mux_shm, c2d_buf) & 63u) == 0, "c2d_buf 64B aligned");
_Static_assert((offsetof(struct rdfi_mux_shm, d2c_buf) & 63u) == 0, "d2c_buf 64B aligned");
_Static_assert((RDFI_MUX_RING_SIZE & (RDFI_MUX_RING_SIZE - 1u)) == 0, "ring size power of 2");
_Static_assert((RDFI_MUX_RING_SIZE & 63u) == 0, "ring size multiple of 64");

static inline uint32_t rdfi_mux_align64(uint32_t n)
{
	return (n + 63u) & ~63u;
}

static inline uint32_t rdfi_mux_slot_len(uint32_t payload_len)
{
	return rdfi_mux_align64((uint32_t)sizeof(struct rdfi_mux_hdr) + payload_len);
}

/*
 * Lock-free SPSC ring push (contiguous records via MUX_REC_PAD at wrap-around).
 * The producer keeps its authoritative head in *priv_head_p (private memory,
 * never read back from SHM) and validates the peer-written *shm_tail_p.
 * Returns:
 *   0 on success,
 *  -EAGAIN if the ring does not have enough free space,
 *  -EPROTO if the peer corrupted *shm_tail_p (misaligned or out of range).
 */
static inline int rdfi_mux_ring_try_push(uint8_t *ring, uint32_t ring_size,
					 uint64_t *priv_head_p, uint64_t *shm_head_p,
					 const uint64_t *shm_tail_p,
					 const struct rdfi_mux_hdr *hdr,
					 const void *payload, uint32_t payload_len)
{
	uint32_t mask = ring_size - 1u;
	uint32_t rec_len = rdfi_mux_slot_len(payload_len);
	uint64_t head = *priv_head_p;
	uint64_t tail = __atomic_load_n(shm_tail_p, __ATOMIC_ACQUIRE);
	uint64_t free_bytes;
	uint32_t idx;
	uint32_t contig;
	uint64_t advance = rec_len;
	uint8_t *dst;

	if ((tail & 63u) != 0 || tail > head || head - tail > ring_size)
		return -EPROTO;

	free_bytes = (uint64_t)ring_size - (head - tail);
	idx = (uint32_t)(head & mask);
	contig = ring_size - idx;

	if (contig < rec_len) {
		if (free_bytes < (uint64_t)contig + rec_len)
			return -EAGAIN;
		struct rdfi_mux_hdr pad;
		memset(&pad, 0, sizeof(pad));
		pad.magic = RDFI_MUX_REC_MAGIC;
		pad.type = RDFI_MUX_REC_PAD;
		pad.payload_len = contig - (uint32_t)sizeof(struct rdfi_mux_hdr);
		memcpy(ring + idx, &pad, sizeof(pad));
		dst = ring;
		advance = (uint64_t)contig + rec_len;
	} else {
		if (free_bytes < rec_len)
			return -EAGAIN;
		dst = ring + idx;
	}

	memcpy(dst, hdr, sizeof(*hdr));
	if (payload_len && payload)
		memcpy(dst + sizeof(*hdr), payload, payload_len);

	head += advance;
	*priv_head_p = head;
	__atomic_store_n(shm_head_p, head, __ATOMIC_RELEASE);
	return 0;
}

/*
 * Lock-free SPSC ring push from an iovec slice (avoids extra staging copy on
 * the client TX path). Uses private producer head and validates peer tail.
 */
static inline int rdfi_mux_ring_try_push_iov(uint8_t *ring, uint32_t ring_size,
					     uint64_t *priv_head_p, uint64_t *shm_head_p,
					     const uint64_t *shm_tail_p,
					     const struct rdfi_mux_hdr *hdr,
					     const struct iovec *iov, size_t iov_count,
					     size_t iov_offset, uint32_t payload_len)
{
	uint32_t mask = ring_size - 1u;
	uint32_t rec_len = rdfi_mux_slot_len(payload_len);
	uint64_t head = *priv_head_p;
	uint64_t tail = __atomic_load_n(shm_tail_p, __ATOMIC_ACQUIRE);
	uint64_t free_bytes;
	uint32_t idx;
	uint32_t contig;
	uint64_t advance = rec_len;
	uint8_t *dst;

	if ((tail & 63u) != 0 || tail > head || head - tail > ring_size)
		return -EPROTO;

	free_bytes = (uint64_t)ring_size - (head - tail);
	idx = (uint32_t)(head & mask);
	contig = ring_size - idx;

	if (contig < rec_len) {
		if (free_bytes < (uint64_t)contig + rec_len)
			return -EAGAIN;
		struct rdfi_mux_hdr pad;
		memset(&pad, 0, sizeof(pad));
		pad.magic = RDFI_MUX_REC_MAGIC;
		pad.type = RDFI_MUX_REC_PAD;
		pad.payload_len = contig - (uint32_t)sizeof(struct rdfi_mux_hdr);
		memcpy(ring + idx, &pad, sizeof(pad));
		dst = ring;
		advance = (uint64_t)contig + rec_len;
	} else {
		if (free_bytes < rec_len)
			return -EAGAIN;
		dst = ring + idx;
	}

	memcpy(dst, hdr, sizeof(*hdr));
	if (payload_len) {
		uint8_t *out = dst + sizeof(*hdr);
		size_t skip = iov_offset;
		size_t left = payload_len;
		for (size_t i = 0; i < iov_count && left > 0; i++) {
			if (skip >= iov[i].iov_len) {
				skip -= iov[i].iov_len;
				continue;
			}
			size_t avail = iov[i].iov_len - skip;
			size_t take = avail < left ? avail : left;
			memcpy(out, (const uint8_t *)iov[i].iov_base + skip, take);
			out += take;
			left -= take;
			skip = 0;
		}
	}

	head += advance;
	*priv_head_p = head;
	__atomic_store_n(shm_head_p, head, __ATOMIC_RELEASE);
	return 0;
}

/*
 * Lock-free SPSC ring peek: copies the next valid record's header into *hdr_out
 * (avoiding TOCTOU double-fetches from SHM), automatically skipping PAD records.
 * The consumer keeps its authoritative tail in *priv_tail_p (private memory)
 * and validates the peer-written *shm_head_p.
 * Returns:
 *   1 if a record is ready (*payload_out points into ring, *slot_len_out is advance),
 *   0 if the ring is empty,
 *  -EPROTO if the ring contains a malformed/corrupted index or record.
 */
static inline int rdfi_mux_ring_peek(const uint8_t *ring, uint32_t ring_size,
				     const uint64_t *shm_head_p,
				     uint64_t *priv_tail_p, uint64_t *shm_tail_p,
				     struct rdfi_mux_hdr *hdr_out,
				     const uint8_t **payload_out,
				     uint32_t *slot_len_out)
{
	uint32_t mask = ring_size - 1u;
	uint64_t head = __atomic_load_n(shm_head_p, __ATOMIC_ACQUIRE);
	uint64_t tail = *priv_tail_p;

	if ((head & 63u) != 0 || head < tail || head - tail > ring_size)
		return -EPROTO;

	while (tail < head) {
		uint64_t avail = head - tail;
		uint32_t idx = (uint32_t)(tail & mask);
		uint32_t contig = ring_size - idx;
		struct rdfi_mux_hdr h;
		uint32_t slen;

		if (avail > ring_size || avail < sizeof(h) || contig < sizeof(h))
			return -EPROTO;
		memcpy(&h, ring + idx, sizeof(h));
		if (h.magic != RDFI_MUX_REC_MAGIC)
			return -EPROTO;
		if (h.type == RDFI_MUX_REC_PAD) {
			if (h.payload_len > contig - sizeof(h))
				return -EPROTO;
			slen = rdfi_mux_slot_len(h.payload_len);
			if (slen > contig || slen > avail)
				return -EPROTO;
			tail += slen;
			*priv_tail_p = tail;
			__atomic_store_n(shm_tail_p, tail, __ATOMIC_RELEASE);
			continue;
		}
		if (h.payload_len > RDFI_MUX_CHUNK_MAX)
			return -EPROTO;
		slen = rdfi_mux_slot_len(h.payload_len);
		if (slen > contig || slen > avail)
			return -EPROTO;
		*hdr_out = h;
		*payload_out = ring + idx + sizeof(h);
		*slot_len_out = slen;
		return 1;
	}
	return 0;
}

static inline void rdfi_mux_ring_consume(uint64_t *priv_tail_p, uint64_t *shm_tail_p,
					 uint32_t slot_len)
{
	uint64_t tail = *priv_tail_p + slot_len;

	*priv_tail_p = tail;
	__atomic_store_n(shm_tail_p, tail, __ATOMIC_RELEASE);
}

/* ---- Portable POSIX/BSD/Linux socket & path helpers -------------------- */

#ifdef MSG_NOSIGNAL
#define RDFI_MUX_MSG_NOSIGNAL MSG_NOSIGNAL
#else
#define RDFI_MUX_MSG_NOSIGNAL 0
#endif

static inline void rdfi_mux_set_nosigpipe(int fd)
{
#ifdef SO_NOSIGPIPE
	int one = 1;

	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
	(void)fd;
#endif
}

static inline void rdfi_mux_set_cloexec(int fd)
{
	int fl = fcntl(fd, F_GETFD);

	if (fl >= 0)
		(void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

static inline void rdfi_mux_set_nonblock(int fd)
{
	int fl = fcntl(fd, F_GETFL);

	if (fl >= 0)
		(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static inline void rdfi_mux_set_blocking(int fd)
{
	int fl = fcntl(fd, F_GETFL);

	if (fl >= 0 && (fl & O_NONBLOCK))
		(void)fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
}

/* Same-UID peer verification on Unix domain sockets (Linux + macOS). */
static inline int rdfi_mux_check_peer_uid(int fd)
{
	uid_t me = geteuid();
#if defined(__linux__)
	struct ucred cred;
	socklen_t len = sizeof(cred);

	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0)
		return -errno;
	return cred.uid == me ? 0 : -EACCES;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
	uid_t euid = (uid_t)-1;
	gid_t egid = (gid_t)-1;

	if (getpeereid(fd, &euid, &egid) != 0)
		return -errno;
	return euid == me ? 0 : -EACCES;
#else
	(void)fd;
	(void)me;
	return 0;
#endif
}

/* Exact write/read over a blocking Unix socket. */
static inline int rdfi_mux_write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;

	while (len > 0) {
		ssize_t n = send(fd, p, len, RDFI_MUX_MSG_NOSIGNAL);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (n == 0)
			return -EPIPE;
		p += (size_t)n;
		len -= (size_t)n;
	}
	return 0;
}

static inline int rdfi_mux_read_all(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;

	while (len > 0) {
		ssize_t n = recv(fd, p, len, 0);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (n == 0)
			return -ECONNRESET;
		p += (size_t)n;
		len -= (size_t)n;
	}
	return 0;
}

/* Send a control payload + optional FD via SCM_RIGHTS. */
static inline int rdfi_mux_send_with_fd(int sock, const void *buf, size_t len, int pass_fd)
{
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };
	struct msghdr msg;
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(sizeof(int))];
	} cmsg_u;

	memset(&msg, 0, sizeof(msg));
	memset(&cmsg_u, 0, sizeof(cmsg_u));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;

	if (pass_fd >= 0) {
		struct cmsghdr *cmsg;

		msg.msg_control = cmsg_u.buf;
		msg.msg_controllen = sizeof(cmsg_u.buf);
		cmsg = CMSG_FIRSTHDR(&msg);
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		cmsg->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cmsg), &pass_fd, sizeof(int));
	}

	for (;;) {
		ssize_t n = sendmsg(sock, &msg, RDFI_MUX_MSG_NOSIGNAL);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		return (size_t)n == len ? 0 : -EIO;
	}
}

/* Receive a control payload + optional FD via SCM_RIGHTS. */
static inline int rdfi_mux_recv_with_fd(int sock, void *buf, size_t len, int *fd_out)
{
	struct iovec iov = { .iov_base = buf, .iov_len = len };
	struct msghdr msg;
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(sizeof(int))];
	} cmsg_u;
	ssize_t n;

	if (fd_out)
		*fd_out = -1;
	memset(&msg, 0, sizeof(msg));
	memset(&cmsg_u, 0, sizeof(cmsg_u));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cmsg_u.buf;
	msg.msg_controllen = sizeof(cmsg_u.buf);

	for (;;) {
		n = recvmsg(sock, &msg, 0);
		if (n < 0 && errno == EINTR)
			continue;
		break;
	}
	if (n < 0)
		return -errno;
	if (n == 0)
		return -ECONNRESET;

	if (fd_out) {
		for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg;
		     cmsg = CMSG_NXTHDR(&msg, cmsg)) {
			if (cmsg->cmsg_level == SOL_SOCKET &&
			    cmsg->cmsg_type == SCM_RIGHTS &&
			    cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
				int rfd = -1;

				memcpy(&rfd, CMSG_DATA(cmsg), sizeof(int));
				rdfi_mux_set_cloexec(rfd);
				*fd_out = rfd;
				break;
			}
		}
	}

	if ((size_t)n < len) {
		int rc = rdfi_mux_read_all(sock, (uint8_t *)buf + (size_t)n, len - (size_t)n);

		if (rc) {
			if (fd_out && *fd_out >= 0) {
				close(*fd_out);
				*fd_out = -1;
			}
			return rc;
		}
	}
	return 0;
}

static inline uint64_t rdfi_mux_fnv1a_str(uint64_t h, const char *tag, const char *val)
{
	const unsigned char *p;

	for (p = (const unsigned char *)tag; *p; p++) {
		h ^= *p;
		h *= 1099511628211ULL;
	}
	h ^= (unsigned char)'=';
	h *= 1099511628211ULL;
	if (val) {
		for (p = (const unsigned char *)val; *p; p++) {
			h ^= *p;
			h *= 1099511628211ULL;
		}
	}
	h ^= 0xffu;
	h *= 1099511628211ULL;
	return h;
}

/*
 * Ensure per-UID 0700 mux directory exists and compute scoped socket/lock paths.
 * Prefers $XDG_RUNTIME_DIR (already per-UID 0700 on Linux, preventing local
 * squatting in /tmp), then $TMPDIR (per-user on macOS), falling back to /tmp
 * when missing, unusable, or too long for sockaddr_un.sun_path (104 B on macOS).
 */
static inline int rdfi_mux_try_base_dir(const char *base, bool require_private,
					uid_t uid, char *dir_out, size_t dir_sz)
{
	struct stat st;
	size_t blen;
	int n;

	if (!base || base[0] != '/')
		return -ENOENT;
	blen = strlen(base);
	while (blen > 1 && base[blen - 1] == '/')
		blen--;
	/* Room for "/rdmany-mux-<uid>/m-<16hex>.sock\0" (<= 48 bytes). */
	if (blen + 48 >= sizeof(((struct sockaddr_un *)0)->sun_path))
		return -ENAMETOOLONG;
	if (lstat(base, &st) != 0)
		return -errno;
	if (!S_ISDIR(st.st_mode))
		return -ENOTDIR;
	if (require_private && (st.st_uid != uid || (st.st_mode & 0077) != 0))
		return -EACCES;
	if (access(base, W_OK | X_OK) != 0)
		return -errno;

	n = snprintf(dir_out, dir_sz, "%.*s/rdmany-mux-%u", (int)blen, base, (unsigned int)uid);
	if (n < 0 || (size_t)n >= dir_sz)
		return -ENAMETOOLONG;
	if (mkdir(dir_out, 0700) != 0 && errno != EEXIST)
		return -errno;
	if (lstat(dir_out, &st) != 0)
		return -errno;
	if (!S_ISDIR(st.st_mode) || st.st_uid != uid)
		return -EACCES;
	if ((st.st_mode & 0777) != 0700) {
		if (chmod(dir_out, 0700) != 0)
			return -errno;
	}
	return 0;
}

static inline int rdfi_mux_scope_paths(const char *domain_name,
				       const char *mux_id,
				       unsigned int mux_port,
				       const char *addr_param,
				       const char *devices_param,
				       const char *verbs_lib_param,
				       char *dir_out, size_t dir_sz,
				       char *sock_out, size_t sock_sz,
				       char *lock_out, size_t lock_sz)
{
	uint64_t h = 14695981039346656037ULL;
	char port_buf[16];
	uid_t uid = geteuid();
	int rc, n;

	snprintf(port_buf, sizeof(port_buf), "%u", mux_port);
	h = rdfi_mux_fnv1a_str(h, "dom", domain_name ? domain_name : "");
	h = rdfi_mux_fnv1a_str(h, "id", mux_id ? mux_id : "");
	h = rdfi_mux_fnv1a_str(h, "port", port_buf);
	h = rdfi_mux_fnv1a_str(h, "addr", addr_param ? addr_param : "");
	h = rdfi_mux_fnv1a_str(h, "devs", devices_param ? devices_param : "");
	h = rdfi_mux_fnv1a_str(h, "vlib", verbs_lib_param ? verbs_lib_param : "");
	h = rdfi_mux_fnv1a_str(h, "sim", getenv("RDMANY_SIM"));
	h = rdfi_mux_fnv1a_str(h, "bk", getenv("RDMANY_BACKEND"));
	h = rdfi_mux_fnv1a_str(h, "peer", getenv("FI_RDMANY_MUX_PEER"));

	/*
	 * 1. $XDG_RUNTIME_DIR (per-UID 0700 on Linux — immune to /tmp squatting)
	 * 2. $TMPDIR (per-user on macOS; note launchers may forward head-node TMPDIR
	 *    that does not exist on remote Macs, in which case we fall back to /tmp)
	 * 3. /tmp fallback
	 */
	rc = rdfi_mux_try_base_dir(getenv("XDG_RUNTIME_DIR"), true, uid, dir_out, dir_sz);
	if (rc != 0)
		rc = rdfi_mux_try_base_dir(getenv("TMPDIR"), false, uid, dir_out, dir_sz);
	if (rc != 0)
		rc = rdfi_mux_try_base_dir("/tmp", false, uid, dir_out, dir_sz);
	if (rc != 0)
		return rc;

	n = snprintf(sock_out, sock_sz, "%s/m-%016llx.sock", dir_out, (unsigned long long)h);
	if (n < 0 || (size_t)n >= sock_sz ||
	    (size_t)n >= sizeof(((struct sockaddr_un *)0)->sun_path))
		return -ENAMETOOLONG;

	n = snprintf(lock_out, lock_sz, "%s/m-%016llx.lock", dir_out, (unsigned long long)h);
	if (n < 0 || (size_t)n >= lock_sz)
		return -ENAMETOOLONG;

	return 0;
}

static inline uint64_t rdfi_mux_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

#endif /* RDMANY_MUX_H */
