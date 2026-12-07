/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rcm_hmac.h - SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104), written for the connection manager's challenge
 * and response (rcm_wire.h, version 2): a cable's key proves itself without crossing the network.
 *
 * Header only, so that the engine's tests check it against the published vectors (FIPS 180-2's for SHA-256 and the
 * lengths around a block's padding; RFC 4231's for HMAC). Not for anything else: no streaming interface beyond what
 * HMAC needs, no claim of resistance to timing analysis beyond the constant-time comparison below.
 */
#ifndef RCM_HMAC_H
#define RCM_HMAC_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct rcm_sha256 {
	uint32_t h[8];
	uint64_t len;		/* bytes hashed so far */
	uint8_t buf[64];
	size_t n;		/* bytes in buf */
};

static const uint32_t rcm_sha256_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static inline uint32_t rcm_ror32(uint32_t x, unsigned int n) { return (x >> n) | (x << (32 - n)); }

static inline void rcm_sha256_block(struct rcm_sha256 *c, const uint8_t *p)
{
	uint32_t w[64], a, b, d, e, f, g, h, cc, t1, t2;
	int i;

	for (i = 0; i < 16; i++)
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	for (i = 16; i < 64; i++) {
		uint32_t s0 = rcm_ror32(w[i - 15], 7) ^ rcm_ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = rcm_ror32(w[i - 2], 17) ^ rcm_ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
	e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
	for (i = 0; i < 64; i++) {
		uint32_t S1 = rcm_ror32(e, 6) ^ rcm_ror32(e, 11) ^ rcm_ror32(e, 25);
		uint32_t ch = (e & f) ^ (~e & g);
		uint32_t S0 = rcm_ror32(a, 2) ^ rcm_ror32(a, 13) ^ rcm_ror32(a, 22);
		uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);

		t1 = h + S1 + ch + rcm_sha256_k[i] + w[i];
		t2 = S0 + maj;
		h = g; g = f; f = e; e = d + t1;
		d = cc; cc = b; b = a; a = t1 + t2;
	}
	c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
	c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static inline void rcm_sha256_init(struct rcm_sha256 *c)
{
	static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
					0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };

	memcpy(c->h, iv, sizeof(iv));
	c->len = 0;
	c->n = 0;
}

static inline void rcm_sha256_update(struct rcm_sha256 *c, const void *data, size_t len)
{
	const uint8_t *p = data;

	c->len += len;
	while (len) {
		size_t k = 64 - c->n < len ? 64 - c->n : len;

		memcpy(c->buf + c->n, p, k);
		c->n += k;
		p += k;
		len -= k;
		if (c->n == 64) {
			rcm_sha256_block(c, c->buf);
			c->n = 0;
		}
	}
}

static inline void rcm_sha256_final(struct rcm_sha256 *c, uint8_t out[32])
{
	uint64_t bits = c->len * 8;
	uint8_t pad = 0x80, zero = 0, lenbe[8];
	int i;

	rcm_sha256_update(c, &pad, 1);
	while (c->n != 56)
		rcm_sha256_update(c, &zero, 1);
	for (i = 0; i < 8; i++)
		lenbe[i] = (uint8_t)(bits >> (56 - 8 * i));
	rcm_sha256_update(c, lenbe, 8);
	for (i = 0; i < 8; i++) {
		out[4 * i] = (uint8_t)(c->h[i] >> 24);
		out[4 * i + 1] = (uint8_t)(c->h[i] >> 16);
		out[4 * i + 2] = (uint8_t)(c->h[i] >> 8);
		out[4 * i + 3] = (uint8_t)c->h[i];
	}
}

static inline void rcm_sha256(const void *data, size_t len, uint8_t out[32])
{
	struct rcm_sha256 c;

	rcm_sha256_init(&c);
	rcm_sha256_update(&c, data, len);
	rcm_sha256_final(&c, out);
}

/* HMAC-SHA256 of the concatenation of n parts (part[i] of length plen[i]) under key */
static inline void rcm_hmac_sha256(const void *key, size_t klen, const void *const *part, const size_t *plen,
				   int n, uint8_t out[32])
{
	uint8_t k[64], pad[64], inner[32];
	struct rcm_sha256 c;
	int i;

	memset(k, 0, sizeof(k));
	if (klen > 64)
		rcm_sha256(key, klen, k);
	else
		memcpy(k, key, klen);
	for (i = 0; i < 64; i++)
		pad[i] = k[i] ^ 0x36;
	rcm_sha256_init(&c);
	rcm_sha256_update(&c, pad, 64);
	for (i = 0; i < n; i++)
		rcm_sha256_update(&c, part[i], plen[i]);
	rcm_sha256_final(&c, inner);
	for (i = 0; i < 64; i++)
		pad[i] = k[i] ^ 0x5c;
	rcm_sha256_init(&c);
	rcm_sha256_update(&c, pad, 64);
	rcm_sha256_update(&c, inner, 32);
	rcm_sha256_final(&c, out);
}

/* equal in constant time for n bytes: 1 or 0 */
static inline int rcm_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
	uint8_t d = 0;

	for (size_t i = 0; i < n; i++)
		d |= a[i] ^ b[i];
	return d == 0;
}

#endif /* RCM_HMAC_H */
