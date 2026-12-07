/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * crc32c.h - CRC-32C (Castagnoli; reflected polynomial 0x82F63B78, initial value and final xor 0xFFFFFFFF, the
 * check of iSCSI and SCTP): the check of stage R2's units (wire.h, tb_sum). One standard function, so every way of
 * computing it below gives the same value for the same bytes, on every system; tests/test_layout.c pins each way it
 * builds with RFC 3720's vectors and checks them against one another over random data.
 *   - x86-64 whose processor has SSE4.2 (asked at run time): the crc32 instruction, over three streams at once whose
 *     values are then combined (the instruction takes three cycles and starts one each cycle);
 *   - arm64 built with the CRC extension (__ARM_FEATURE_CRC32: every Apple processor): the same with __crc32cd;
 *   - anywhere else: a table, eight bytes at a time.
 * Header only, so that it needs no build entry of its own: each file that uses it gets its own tables, made at its
 * first call.
 *
 * rdmany_crc32c(crc, p, n): the CRC-32C of n bytes at p, continuing from the CRC-32C crc of the bytes before them (0 for
 * none): rdmany_crc32c(rdmany_crc32c(0, a, na), b, nb) is the CRC-32C of a then b.
 */
#ifndef RDMANY_CRC32C_H
#define RDMANY_CRC32C_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <nmmintrin.h>
#define RDMANY_CRC32C_X86 1
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#define RDMANY_CRC32C_ARM 1
#endif

#define RDMANY_CRC32C_POLY  0x82F63B78u     /* reflected */
#define RDMANY_CRC32C_UNUSED __attribute__((unused))      /* a file that includes this header need not use all of it */
#define RDMANY_CRC32C_LEVELS 8              /* the streams' lengths: three of 8192 bytes while that much is left, then of
					  * 4096, 2048 ... down to 64, each at most once: the fewer the combinations, the
					  * nearer to the instruction's rate */
#define RDMANY_CRC32C_TOP   8192u

struct rdmany_crc32c_tables {
	uint32_t sw[8][256];            /* the table: sw[k][b] is byte b's effect k bytes before the end of 8 */
	uint32_t shift[RDMANY_CRC32C_LEVELS][4][256];     /* shift[k]: the register after RDMANY_CRC32C_TOP >> k zero bytes,
							 * byte by byte of the register */
	int hw;                         /* the instruction is there and used */
};

RDMANY_CRC32C_UNUSED static struct rdmany_crc32c_tables rdmany_crc32c_t;
RDMANY_CRC32C_UNUSED static pthread_once_t rdmany_crc32c_once = PTHREAD_ONCE_INIT;

/* GF(2): a 32x32 matrix (one column per bit) times a vector, and a matrix squared */
static inline uint32_t rdmany_crc32c_times(const uint32_t *mat, uint32_t vec)
{
	uint32_t sum = 0;

	for (; vec; vec >>= 1, mat++)
		if (vec & 1)
			sum ^= *mat;
	return sum;
}

static inline void rdmany_crc32c_square(uint32_t *sq, const uint32_t *mat)
{
	for (int n = 0; n < 32; n++)
		sq[n] = rdmany_crc32c_times(mat, mat[n]);
}

/* The table of what feeding `len` zero bytes (a power of two) does to the register, by bytes of the register. */
static inline void rdmany_crc32c_shift_table(uint32_t tab[4][256], uint32_t len)
{
	uint32_t op[32], sq[32];

	op[0] = RDMANY_CRC32C_POLY;        /* one zero bit */
	for (int n = 1; n < 32; n++)
		op[n] = 1u << (n - 1);
	for (uint32_t bits = 1; bits < 8 * len; bits <<= 1) {
		rdmany_crc32c_square(sq, op);
		memcpy(op, sq, sizeof(op));
	}
	for (int k = 0; k < 4; k++)
		for (uint32_t b = 0; b < 256; b++)
			tab[k][b] = rdmany_crc32c_times(op, b << (8 * k));
}

static inline uint32_t rdmany_crc32c_shift(const uint32_t tab[4][256], uint32_t reg)
{
	return tab[0][reg & 0xFF] ^ tab[1][(reg >> 8) & 0xFF] ^ tab[2][(reg >> 16) & 0xFF] ^ tab[3][reg >> 24];
}

RDMANY_CRC32C_UNUSED static void rdmany_crc32c_init(void)
{
	struct rdmany_crc32c_tables *t = &rdmany_crc32c_t;

	for (uint32_t n = 0; n < 256; n++) {
		uint32_t c = n;
		for (int k = 0; k < 8; k++)
			c = (c & 1) ? (c >> 1) ^ RDMANY_CRC32C_POLY : c >> 1;
		t->sw[0][n] = c;
	}
	for (uint32_t n = 0; n < 256; n++)
		for (int k = 1; k < 8; k++)
			t->sw[k][n] = (t->sw[k - 1][n] >> 8) ^ t->sw[0][t->sw[k - 1][n] & 0xFF];
	for (int k = 0; k < RDMANY_CRC32C_LEVELS; k++)
		rdmany_crc32c_shift_table(t->shift[k], RDMANY_CRC32C_TOP >> k);
#if defined(RDMANY_CRC32C_X86)
	t->hw = __builtin_cpu_supports("sse4.2");
#elif defined(RDMANY_CRC32C_ARM)
	t->hw = 1;
#endif
}

static inline const struct rdmany_crc32c_tables *rdmany_crc32c_tabs(void)
{
	pthread_once(&rdmany_crc32c_once, rdmany_crc32c_init);
	return &rdmany_crc32c_t;
}

/* The table's way, on the register (not inverted). Eight bytes at a time where they load as little-endian. */
static inline uint32_t rdmany_crc32c_sw_reg(uint32_t reg, const uint8_t *p, size_t n)
{
	const struct rdmany_crc32c_tables *t = rdmany_crc32c_tabs();

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	for (; n >= 8; p += 8, n -= 8) {
		uint32_t lo, hi;
		memcpy(&lo, p, 4);
		memcpy(&hi, p + 4, 4);
		lo ^= reg;
		reg = t->sw[7][lo & 0xFF] ^ t->sw[6][(lo >> 8) & 0xFF] ^ t->sw[5][(lo >> 16) & 0xFF] ^ t->sw[4][lo >> 24] ^
		      t->sw[3][hi & 0xFF] ^ t->sw[2][(hi >> 8) & 0xFF] ^ t->sw[1][(hi >> 16) & 0xFF] ^ t->sw[0][hi >> 24];
	}
#endif
	for (; n; p++, n--)
		reg = t->sw[0][(reg ^ *p) & 0xFF] ^ (reg >> 8);
	return reg;
}

#if defined(RDMANY_CRC32C_X86) || defined(RDMANY_CRC32C_ARM)
#if defined(RDMANY_CRC32C_X86)
#define RDMANY_CRC32C_HW_ATTR __attribute__((target("sse4.2")))
RDMANY_CRC32C_HW_ATTR static inline uint64_t rdmany_crc32c_step(uint64_t reg, const uint8_t *p)
{
	uint64_t v;
	memcpy(&v, p, 8);
	return _mm_crc32_u64(reg, v);
}
RDMANY_CRC32C_HW_ATTR static inline uint64_t rdmany_crc32c_step1(uint64_t reg, uint8_t b)
{
	return _mm_crc32_u8((uint32_t)reg, b);
}
#else
#define RDMANY_CRC32C_HW_ATTR
static inline uint64_t rdmany_crc32c_step(uint64_t reg, const uint8_t *p)
{
	uint64_t v;
	memcpy(&v, p, 8);
	return __crc32cd((uint32_t)reg, v);
}
static inline uint64_t rdmany_crc32c_step1(uint64_t reg, uint8_t b)
{
	return __crc32cb((uint32_t)reg, b);
}
#endif

/* Three streams of `len` bytes from p, combined into reg: the register after A then B then C is
 * shift(shift(a) ^ b) ^ c, where a, b and c are each stream's register (a from reg, b and c from 0). */
RDMANY_CRC32C_HW_ATTR static inline uint64_t rdmany_crc32c_three(uint64_t reg, const uint8_t *p, size_t len,
							   const uint32_t tab[4][256])
{
	uint64_t a = reg, b = 0, c = 0;

	for (size_t i = 0; i < len; i += 8) {
		a = rdmany_crc32c_step(a, p + i);
		b = rdmany_crc32c_step(b, p + len + i);
		c = rdmany_crc32c_step(c, p + 2 * len + i);
	}
	return rdmany_crc32c_shift(tab, rdmany_crc32c_shift(tab, (uint32_t)a) ^ (uint32_t)b) ^ (uint32_t)c;
}

/* The instruction's way, on the register (not inverted). */
RDMANY_CRC32C_HW_ATTR static inline uint32_t rdmany_crc32c_hw_reg(uint32_t reg32, const uint8_t *p, size_t n)
{
	const struct rdmany_crc32c_tables *t = rdmany_crc32c_tabs();
	uint64_t reg = reg32;

	for (; n >= 3 * RDMANY_CRC32C_TOP; p += 3 * RDMANY_CRC32C_TOP, n -= 3 * RDMANY_CRC32C_TOP)
		reg = rdmany_crc32c_three(reg, p, RDMANY_CRC32C_TOP, t->shift[0]);
	for (int k = 1; k < RDMANY_CRC32C_LEVELS; k++) {
		size_t len = RDMANY_CRC32C_TOP >> k;
		if (n >= 3 * len) {
			reg = rdmany_crc32c_three(reg, p, len, t->shift[k]);
			p += 3 * len;
			n -= 3 * len;
		}
	}
	for (; n >= 8; p += 8, n -= 8)
		reg = rdmany_crc32c_step(reg, p);
	for (; n; p++, n--)
		reg = rdmany_crc32c_step1(reg, *p);
	return (uint32_t)reg;
}
#endif

/* Each way, for the tests: the table's always; the instruction's where it is built and the processor has it (1),
 * else the table's (0). */
static inline uint32_t rdmany_crc32c_sw(uint32_t crc, const void *p, size_t n)
{
	return ~rdmany_crc32c_sw_reg(~crc, (const uint8_t *)p, n);
}

static inline int rdmany_crc32c_hw(uint32_t *crc, const void *p, size_t n)
{
#if defined(RDMANY_CRC32C_X86) || defined(RDMANY_CRC32C_ARM)
	if (rdmany_crc32c_tabs()->hw) {
		*crc = ~rdmany_crc32c_hw_reg(~*crc, (const uint8_t *)p, n);
		return 1;
	}
#endif
	*crc = rdmany_crc32c_sw(*crc, p, n);
	return 0;
}

static inline uint32_t rdmany_crc32c(uint32_t crc, const void *p, size_t n)
{
	rdmany_crc32c_hw(&crc, p, n);
	return crc;
}

#endif /* RDMANY_CRC32C_H */
