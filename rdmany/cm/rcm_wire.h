/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rcm_wire.h - what two connection managers of this project say to each other (version 2: over TCP).
 *
 * One TCP connection per attempt: the active end connects to the passive end's TCP port (the connection
 * manager's port plus RCM_PORT_OFFSET). The passive end speaks first, CHALLENGE, with a nonce. The active end
 * answers HELLO, with a nonce of its own and, for each cable it offers, a tag: an HMAC of both nonces under the
 * cable's key (the two domain UUIDs, which never cross the network). The passive end answers HELLO_REPLY with
 * the cable it matched and a proof under the same key, which the active end checks; when no tag matches it
 * closes the connection with no word, as for a frame it does not understand. A probe (rdma_resolve_addr) stops
 * there and closes. A connection goes on with
 * InfiniBand's exchange, with InfiniBand's fields and private-data sizes: REQ, REP, RTU, REJ, DREQ, DREP, and for
 * datagram port spaces SIDR_REQ and SIDR_REP. The TCP connection then lives as long as the connection, and its
 * end without DREQ is the peer's end.
 *
 * Every message is a 16-byte frame header and a payload of at most RCM_PAYLOAD_MAX bytes, little-endian, packed
 * by the helpers below (no structure is sent as it lies in memory). A receiver closes the connection on any frame
 * whose magic, version, type or length is not one it knows; fields are range-checked where they are read.
 * Header only, so that the engine's tests can use it.
 */
#ifndef RCM_WIRE_H
#define RCM_WIRE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "rcm_hmac.h"

#define RCM_MAGIC		0x4d434d52u	/* "RMCM" */
#define RCM_VERSION		2	/* the challenge and response */
#define RCM_FRAME_HDR		16
#define RCM_PAYLOAD_MAX		1024
#define RCM_PORT_OFFSET		10000		/* TCP port = connection-manager port + this */
#define RCM_PORT_MAX		(65535 - RCM_PORT_OFFSET)	/* higher connection-manager ports are refused */
#define RCM_MAX_KEYS		8		/* cables named in one HELLO */
#define RCM_NGID		4
#define RCM_NONCE		16
#define RCM_TAG			16		/* a tag or a proof: HMAC-SHA256 cut to 16 bytes */
/* HELLO_REPLY's payload: status, index, end, features, proof, the GIDs, LID, MTU */
#define RCM_REPLY_LEN		(3 + 4 + RCM_TAG + RCM_NGID * 16 + 3)

/* InfiniBand's private-data sizes, less the 36-byte header the kernel's manager puts first in a request for
 * port spaces other than RDMA_PS_IB (linux include/rdma/ib_cm.h, drivers/infiniband/core/cma.c struct cma_hdr) */
#define RCM_CMA_HDR		36
#define RCM_REQ_PD		92
#define RCM_REP_PD		196
#define RCM_REJ_PD		148
#define RCM_SIDR_REQ_PD		216
#define RCM_SIDR_REP_PD		136

/* InfiniBand's reject reasons used here */
#define RCM_REJ_NO_RESOURCES	3
#define RCM_REJ_TIMEOUT		4
#define RCM_REJ_INVALID_SID	8	/* no listener: what the kernel's manager reports */
#define RCM_REJ_INVALID_GID	12	/* this project's use: the two hosts share no cable */
#define RCM_REJ_CONSUMER	28
#define RCM_REJ_CLASS_VERSION	31	/* this project's use: the other manager speaks another version */
#define RCM_SIDR_UNSUPPORTED	1	/* a SIDR_REP status: no listener of that port space */

enum rcm_msg {
	RCM_MSG_HELLO = 1,
	RCM_MSG_HELLO_REPLY,
	RCM_MSG_REQ,
	RCM_MSG_REP,
	RCM_MSG_RTU,
	RCM_MSG_REJ,
	RCM_MSG_DREQ,
	RCM_MSG_DREP,
	RCM_MSG_SIDR_REQ,
	RCM_MSG_SIDR_REP,
	RCM_MSG_CHALLENGE,
	RCM_MSG_LAST = RCM_MSG_CHALLENGE,
};

/* ---- packing ---- */

struct rcm_buf {
	uint8_t *p;
	size_t len, cap;
	int bad;		/* a read past the end, or a write past the capacity */
};

static inline void rcm_put(struct rcm_buf *b, const void *src, size_t n)
{
	if (b->bad || b->len + n > b->cap) {
		b->bad = 1;
		return;
	}
	memcpy(b->p + b->len, src, n);
	b->len += n;
}

static inline void rcm_put8(struct rcm_buf *b, uint8_t v) { rcm_put(b, &v, 1); }

static inline void rcm_put16(struct rcm_buf *b, uint16_t v)
{
	uint8_t x[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
	rcm_put(b, x, 2);
}

static inline void rcm_put32(struct rcm_buf *b, uint32_t v)
{
	uint8_t x[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
	rcm_put(b, x, 4);
}

static inline void rcm_put64(struct rcm_buf *b, uint64_t v)
{
	rcm_put32(b, (uint32_t)v);
	rcm_put32(b, (uint32_t)(v >> 32));
}

static inline void rcm_get(struct rcm_buf *b, void *dst, size_t n)
{
	if (b->bad || b->len + n > b->cap) {
		b->bad = 1;
		memset(dst, 0, n);
		return;
	}
	memcpy(dst, b->p + b->len, n);
	b->len += n;
}

static inline uint8_t rcm_get8(struct rcm_buf *b)
{
	uint8_t v;
	rcm_get(b, &v, 1);
	return v;
}

static inline uint16_t rcm_get16(struct rcm_buf *b)
{
	uint8_t x[2];
	rcm_get(b, x, 2);
	return (uint16_t)(x[0] | x[1] << 8);
}

static inline uint32_t rcm_get32(struct rcm_buf *b)
{
	uint8_t x[4];
	rcm_get(b, x, 4);
	return (uint32_t)x[0] | (uint32_t)x[1] << 8 | (uint32_t)x[2] << 16 | (uint32_t)x[3] << 24;
}

static inline uint64_t rcm_get64(struct rcm_buf *b)
{
	uint64_t lo = rcm_get32(b);
	return lo | (uint64_t)rcm_get32(b) << 32;
}

/* The frame header, written at the start of a buffer of RCM_FRAME_HDR + RCM_PAYLOAD_MAX bytes once the payload
 * (from offset RCM_FRAME_HDR) is complete. */
static inline void rcm_frame(uint8_t *f, uint8_t type, uint32_t payload)
{
	struct rcm_buf b = { f, 0, RCM_FRAME_HDR, 0 };

	rcm_put32(&b, RCM_MAGIC);
	rcm_put8(&b, RCM_VERSION);
	rcm_put8(&b, type);
	rcm_put16(&b, 0);
	rcm_put32(&b, payload);
	rcm_put32(&b, 0);
}

/* A received header: 0 and its type and payload length, -1 when it is not this protocol, -2 when it is another
 * version of it. */
static inline int rcm_unframe(const uint8_t *f, uint8_t *type, uint32_t *payload)
{
	struct rcm_buf b = { (uint8_t *)f, 0, RCM_FRAME_HDR, 0 };
	uint32_t magic = rcm_get32(&b);
	uint8_t ver = rcm_get8(&b);

	*type = rcm_get8(&b);
	(void)rcm_get16(&b);
	*payload = rcm_get32(&b);
	if (magic != RCM_MAGIC)
		return -1;
	if (ver != RCM_VERSION)
		return -2;
	if (*type < RCM_MSG_HELLO || *type > RCM_MSG_LAST || *payload > RCM_PAYLOAD_MAX)
		return -1;
	return 0;
}

/* HELLO's tag for one cable: HMAC-SHA256(key, "rcm2 hello" | nonce_s | nonce_c | end | ps | port), cut to RCM_TAG
 * bytes. key is the cable's whole key, "<lower domain UUID>|<higher>"; ps and port little-endian. */
static inline void rcm_hello_tag(const char *key, const uint8_t ns[RCM_NONCE], const uint8_t nc[RCM_NONCE],
				 uint8_t end, uint16_t ps, uint16_t port, uint8_t tag[RCM_TAG])
{
	static const char label[] = "rcm2 hello";
	uint8_t tail[5] = { end, (uint8_t)ps, (uint8_t)(ps >> 8), (uint8_t)port, (uint8_t)(port >> 8) }, mac[32];
	const void *part[4] = { label, ns, nc, tail };
	const size_t plen[4] = { sizeof(label) - 1, RCM_NONCE, RCM_NONCE, sizeof(tail) };

	rcm_hmac_sha256(key, strlen(key), part, plen, 4, mac);
	memcpy(tag, mac, RCM_TAG);
}

/* HELLO_REPLY's proof: HMAC-SHA256(key, "rcm2 reply" | nonce_s | nonce_c | end | index), cut to RCM_TAG bytes: the
 * passive end's end and the active end's own number for the cable it matched. */
static inline void rcm_reply_proof(const char *key, const uint8_t ns[RCM_NONCE], const uint8_t nc[RCM_NONCE],
				   uint8_t end, uint8_t idx, uint8_t proof[RCM_TAG])
{
	static const char label[] = "rcm2 reply";
	uint8_t tail[2] = { end, idx }, mac[32];
	const void *part[4] = { label, ns, nc, tail };
	const size_t plen[4] = { sizeof(label) - 1, RCM_NONCE, RCM_NONCE, sizeof(tail) };

	rcm_hmac_sha256(key, strlen(key), part, plen, 4, mac);
	memcpy(proof, mac, RCM_TAG);
}

#endif /* RCM_WIRE_H */
