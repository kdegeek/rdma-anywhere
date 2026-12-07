// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/* test_layout - structure layouts and wire encodings (no backend needed). */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <infiniband/verbs.h>

#include "rdmany/ctlpage.h"
#include "rdmany/transport.h"
#include "rdmany/wire.h"

static int failures;
#define EXPECT(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* link_fault.h's random term (rand:P) exists only in the suite's builds (RDMANY_TESTING), which this program is not:
 * the header alone is taken here as the suite's builds take it. transport.h, which reads RDMANY_TESTING too, is
 * included above, so nothing else changes. */
#define RDMANY_TESTING 1
#include "rdmany/link_fault.h"
#undef RDMANY_TESTING

/* rand:P: about P of the frames hit, independently of the other terms and of the frame's bytes; the same seed and
 * list name give the same frames; another seed, or another list's name, others; P of 0 hits none, 1 hits every
 * frame; and a list after the random term is still read. */
static void check_tbfault_random(void)
{
	struct tbf a, b, c, d;
	uint64_t ha = 0, same = 1, diff = 0, other = 0;

	setenv("RDMANY_FAULT_SEED", "12345", 1);
	setenv("TBF_TEST_A", "rand:0.01", 1);
	setenv("TBF_TEST_B", "rand:0.01", 1);
	tbf_parse(&a, "TBF_TEST_A");
	tbf_parse(&b, "TBF_TEST_A");
	tbf_parse(&d, "TBF_TEST_B");
	EXPECT(a.on && a.n == 1 && a.t[0].kind == 'p' && a.seed == b.seed && a.seed != d.seed);
	for (uint32_t i = 0; i < 1000000; i++) {
		int x = tbf_hit(&a, NULL, 0), y = tbf_hit(&b, NULL, 0), z = tbf_hit(&d, NULL, 0);
		ha += (uint64_t)x;
		same &= x == y;
		other += (uint64_t)(x != z);
	}
	EXPECT(ha > 9500 && ha < 10500);                  /* 10,000 expected; 5 standard deviations either way */
	EXPECT(same);
	EXPECT(other > 15000);                            /* two independent draws at 1 %: about 19,800 differ */
	setenv("RDMANY_FAULT_SEED", "54321", 1);
	tbf_parse(&c, "TBF_TEST_A");
	for (uint32_t i = 0; i < 100000; i++) {
		int x = tbf_hit(&b, NULL, 0), y = tbf_hit(&c, NULL, 0);
		diff += (uint64_t)(x != y);
	}
	EXPECT(c.seed != b.seed && diff > 1000);
	setenv("TBF_TEST_A", "rand:0,5", 1);
	tbf_parse(&a, "TBF_TEST_A");
	EXPECT(a.n == 2 && a.t[0].kind == 'p' && a.t[0].a == 0 && a.t[1].kind == 'k' && a.t[1].a == 5);
	ha = 0;
	for (uint32_t i = 0; i < 1000; i++)
		ha += (uint64_t)tbf_hit(&a, NULL, 0);
	EXPECT(ha == 1);                                  /* the fifth frame only */
	setenv("TBF_TEST_A", "rand:1", 1);
	tbf_parse(&a, "TBF_TEST_A");
	ha = 0;
	for (uint32_t i = 0; i < 1000; i++)
		ha += (uint64_t)tbf_hit(&a, NULL, 0);
	EXPECT(ha == 1000);
	unsetenv("RDMANY_FAULT_SEED");
}

/* CRC-32C, stage R2's unit check (rdmany/crc32c.h): every way this build has of computing it, against RFC 3720's
 * vectors (appendix B.4) and the usual check value, then against one another over random data whose lengths cross
 * the three-stream blocks' sizes (3 x 64 to 3 x 8192), at every alignment; continuation; and rdmany_wire_sum's definition. */
static uint64_t rnd_state = 0x243F6A8885A308D3ull;

static uint32_t rnd(void)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 7;
	rnd_state ^= rnd_state << 17;
	return (uint32_t)rnd_state;
}

static void check_crc32c(void)
{
	static const uint8_t pdu[48] = { 0x01, 0xC0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x14, 0, 0, 0, 0, 0, 0x04, 0,
					 0, 0, 0, 0x14, 0, 0, 0, 0x18, 0x28, 0, 0, 0, 0, 0, 0, 0, 0x02, 0, 0, 0, 0, 0, 0, 0 };
	uint8_t v[32];
	struct { const void *p; size_t n; uint32_t crc; } known[6];
	uint8_t zeros[32], ones[32], up[32], down[32];
	uint32_t c;
	int hw = 0;

	memset(zeros, 0, 32);
	memset(ones, 0xFF, 32);
	for (int i = 0; i < 32; i++) {
		up[i] = (uint8_t)i;
		down[i] = (uint8_t)(31 - i);
	}
	known[0].p = zeros, known[0].n = 32, known[0].crc = 0x8A9136AAu;
	known[1].p = ones, known[1].n = 32, known[1].crc = 0x62A8AB43u;
	known[2].p = up, known[2].n = 32, known[2].crc = 0x46DD794Eu;
	known[3].p = down, known[3].n = 32, known[3].crc = 0x113FDB5Cu;
	known[4].p = pdu, known[4].n = 48, known[4].crc = 0xD9963A56u;
	known[5].p = "123456789", known[5].n = 9, known[5].crc = 0xE3069283u;
	for (int k = 0; k < 6; k++) {
		EXPECT(rdmany_crc32c_sw(0, known[k].p, known[k].n) == known[k].crc);
		c = 0;
		hw = rdmany_crc32c_hw(&c, known[k].p, known[k].n);
		EXPECT(c == known[k].crc);
		EXPECT(rdmany_crc32c(0, known[k].p, known[k].n) == known[k].crc);
	}
	EXPECT(rdmany_crc32c(0, NULL, 0) == 0 && rdmany_crc32c_sw(0, NULL, 0) == 0);
	/* random data: the instruction's way against the table's, lengths around the blocks and beyond a unit (128 KiB),
	 * every alignment; continuation from any split */
	size_t cap = 140000;
	uint8_t *buf = malloc(cap + 16);
	EXPECT(buf != NULL);
	if (!buf)
		return;
	for (size_t i = 0; i < cap + 16; i++)
		buf[i] = (uint8_t)rnd();
	for (int trial = 0; trial < 3000; trial++) {
		size_t n;
		switch (trial % 4) {
		case 0: n = rnd() % 1024; break;
		case 1: n = 3 * (64u << (rnd() % 8)) + (rnd() % 17) - 8; break;
		case 2: n = 3 * 8192 * (1 + rnd() % 5) + (rnd() % 33) - 16; break;
		default: n = rnd() % cap; break;
		}
		size_t off = rnd() % 16, cut = n ? rnd() % (n + 1) : 0;
		uint32_t sw = rdmany_crc32c_sw(0, buf + off, n), h = 0;
		rdmany_crc32c_hw(&h, buf + off, n);
		EXPECT(h == sw);
		EXPECT(rdmany_crc32c(rdmany_crc32c(0, buf + off, cut), buf + off + cut, n - cut) == sw);
		EXPECT(rdmany_crc32c_sw(rdmany_crc32c_sw(0, buf + off, cut), buf + off + cut, n - cut) == sw);
		if (h != sw) {
			printf("crc32c: length %zu at offset %zu: instruction %08x, table %08x\n", n, off, h, sw);
			break;
		}
	}
	/* rdmany_wire_sum: the CRC-32C of the header with the fields a relay changes and its own field as 0, then of the body */
	struct rdmany_wire_bhdr hd = { .magic = RDMANY_WIRE_MAGIC, .kind = TBK_OPS, .flags = TBW_F_SUM, .fseq = 77, .ack = 5, .len = 4144,
			      .stag = 0x1234 };
	uint32_t base = rdmany_wire_sum(&hd, buf, 4112);
	memcpy(v, &hd, sizeof(hd));
	EXPECT(base == rdmany_crc32c_sw(rdmany_crc32c_sw(0, v, sizeof(hd)), buf, 4112));
	hd.flags |= TBW_F_ROUTED;
	hd.dst = 3, hd.src = 4, hd.ttl = 7, hd.hops = 1, hd.raw_len = base;
	EXPECT(rdmany_wire_sum(&hd, buf, 4112) == base);
	hd.fseq++;
	EXPECT(rdmany_wire_sum(&hd, buf, 4112) != base);
	free(buf);
	printf("crc32c: %s\n", hw ? "the processor's instruction and the table checked" : "the table checked (no instruction in this "
	       "build or processor)");
}

int main(void)
{
	/* rdma-core layouts on LP64 (the engine's design notes, section 9) */
	EXPECT(sizeof(struct ibv_sge) == 16);
	EXPECT(sizeof(struct ibv_wc) == 48);
	EXPECT(offsetof(struct ibv_wc, byte_len) == 20);
	EXPECT(offsetof(struct ibv_wc, qp_num) == 28);
	EXPECT(sizeof(struct ibv_recv_wr) == 32);
	EXPECT(offsetof(struct ibv_send_wr, opcode) == 28);
	EXPECT(offsetof(struct ibv_send_wr, send_flags) == 32);
	EXPECT(sizeof(struct ibv_send_wr) == 128);
	EXPECT(offsetof(struct ibv_context, ops) == 8);
	EXPECT(offsetof(struct ibv_context_ops, poll_cq) == 11 * sizeof(void *));
	EXPECT(offsetof(struct ibv_context_ops, post_send) == 25 * sizeof(void *));
	EXPECT(offsetof(struct ibv_context_ops, post_recv) == 26 * sizeof(void *));
	EXPECT(sizeof(struct ibv_context_ops) == 32 * sizeof(void *));
	EXPECT(offsetof(struct ibv_qp, qp_num) == 52);
	EXPECT(offsetof(struct ibv_qp, state) == 56);
	EXPECT(offsetof(struct ibv_cq, cqe) == 28);
	EXPECT(offsetof(struct ibv_context_ops, post_srq_recv) == 20 * sizeof(void *));
	EXPECT(offsetof(struct ibv_qp, srq) == 40);
	EXPECT(offsetof(struct ibv_srq, handle) == 24);
	EXPECT(offsetof(struct ibv_srq, mutex) == 32);
	EXPECT(sizeof(struct ibv_srq_init_attr) == 24);
	EXPECT(IBV_EVENT_SRQ_LIMIT_REACHED == 15 && IBV_EVENT_QP_LAST_WQE_REACHED == 16);
#ifdef RDMANY_VERBS_QP_EX
	/* the extended queue pair at rdma-core 61's offsets (LP64), after its struct ibv_qp */
	EXPECT(offsetof(struct ibv_qp_ex, qp_base) == 0);
	EXPECT(offsetof(struct ibv_qp_ex, comp_mask) == sizeof(struct ibv_qp));
	EXPECT(offsetof(struct ibv_qp_ex, wr_id) == sizeof(struct ibv_qp) + 8);
	EXPECT(offsetof(struct ibv_qp_ex, wr_flags) == sizeof(struct ibv_qp) + 16);
	EXPECT(offsetof(struct ibv_qp_ex, wr_atomic_cmp_swp) == sizeof(struct ibv_qp) + 24);
	EXPECT(offsetof(struct ibv_qp_ex, wr_send) == sizeof(struct ibv_qp) + 80);
	EXPECT(offsetof(struct ibv_qp_ex, wr_set_ud_addr) == sizeof(struct ibv_qp) + 112);
	EXPECT(offsetof(struct ibv_qp_ex, wr_set_inline_data) == sizeof(struct ibv_qp) + 128);
	EXPECT(offsetof(struct ibv_qp_ex, wr_set_sge) == sizeof(struct ibv_qp) + 144);
	EXPECT(offsetof(struct ibv_qp_ex, wr_start) == sizeof(struct ibv_qp) + 160);
	EXPECT(offsetof(struct ibv_qp_ex, wr_complete) == sizeof(struct ibv_qp) + 168);
	EXPECT(offsetof(struct ibv_qp_ex, wr_abort) == sizeof(struct ibv_qp) + 176);
	EXPECT(offsetof(struct ibv_qp_ex, wr_flush) == sizeof(struct ibv_qp) + 192);
	EXPECT(sizeof(struct ibv_qp_ex) == sizeof(struct ibv_qp) + 200);
	EXPECT(offsetof(struct ibv_qp_init_attr_ex, comp_mask) == 60);
	EXPECT(offsetof(struct ibv_qp_init_attr_ex, pd) == 64);
	EXPECT(offsetof(struct ibv_qp_init_attr_ex, rx_hash_conf) == 96);
	EXPECT(offsetof(struct ibv_qp_init_attr_ex, send_ops_flags) == 128);
	EXPECT(sizeof(struct ibv_qp_init_attr_ex) == 136);
	EXPECT(sizeof(struct ibv_data_buf) == 16);
#endif
	EXPECT(offsetof(struct ibv_mr, lkey) == 36);
	EXPECT(sizeof(struct ibv_qp_init_attr) == 64);
	EXPECT(sizeof(struct ibv_ah_attr) == 32);
	EXPECT(offsetof(struct ibv_ah_attr, dlid) == 24);
	EXPECT(offsetof(struct ibv_ah_attr, is_global) == 29);
	EXPECT(offsetof(struct ibv_qp_attr, dest_qp_num) == 28);
	EXPECT(offsetof(struct ibv_qp_attr, ah_attr) == 56);
	EXPECT(sizeof(struct ibv_qp_attr) == 144);
	EXPECT(offsetof(struct ibv_port_attr, gid_tbl_len) == 12);
	EXPECT(offsetof(struct ibv_port_attr, lid) == 34);
	EXPECT(offsetof(struct ibv_port_attr, port_cap_flags2) == 48);
	EXPECT(sizeof(struct ibv_port_attr) >= 52);     /* later fields vary with the header's age */
	EXPECT(offsetof(struct ibv_device, name) == 24);
	EXPECT(IBV_WC_RECV == 128 && IBV_WR_SEND == 2 && IBV_QPT_UC == 3 && IBV_SEND_SIGNALED == 2);
	EXPECT(IBV_QP_AV == 0x80 && IBV_QP_DEST_QPN == 0x100000 && IBV_WC_WR_FLUSH_ERR == 5);

	/* wire layout */
	EXPECT(RDMANY_CH_REC + RDMANY_REC_STRIDE * RDMANY_RING_LEN == RDMANY_CH_CRED && RDMANY_REC_TAIL + 8 == RDMANY_REC_STRIDE);
	/* 0x7F0 of the slot used; one entry more (a record and a credit, 24 bytes) would not fit */
	EXPECT(RDMANY_CH_CRED + 8 * RDMANY_RING_LEN == 0x7F0u && RDMANY_CH_REC + (RDMANY_REC_STRIDE + 8) * (RDMANY_RING_LEN + 1) > RDMANY_SLOT_SIZE);
	EXPECT(RDMANY_SLOT_SIZE == 1u << RDMANY_SLOT_LOG2 && RDMANY_PAGE_SIZE == 1u << RDMANY_PAGE_LOG2 && RDMANY_TABLE == RDMANY_BLOCK_SIZE);
	EXPECT(RDMANY_HDR_PAYLOAD + 4 <= RDMANY_HDR_BITMAP && RDMANY_HDR_BITMAP + RDMANY_HDR_BITMAP_LEN <= RDMANY_HDR_ARRIVAL);
	/* the bitmap names every page of the largest table: 2^16 slots of 2 KiB in pages of 16 KiB */
	EXPECT(RDMANY_HDR_BITMAP_LEN * 8 == (1u << RDMANY_QPN_BITS_MAX) >> (RDMANY_PAGE_LOG2 - RDMANY_SLOT_LOG2));
	EXPECT(RDMANY_HDR_RESERVED + 0x1000 == RDMANY_BLOCK_SIZE);
	/* a layout word of this format never equals one of seven channel slots (ring length | 7 << 8: scale-header-v1's) */
	EXPECT(!RDMANY_LAYOUT_SAME(RDMANY_LAYOUT(RDMANY_RING_LEN, 7), RDMANY_RING_LEN | 7u << 8));
	EXPECT(RDMANY_LAYOUT(RDMANY_RING_LEN, 16) == 0x0E0B1052u && RDMANY_LAYOUT_K(RDMANY_LAYOUT(RDMANY_RING_LEN, 13)) == 13);
	EXPECT(RDMANY_LAYOUT_SAME(RDMANY_LAYOUT(RDMANY_RING_LEN, 13), RDMANY_LAYOUT(RDMANY_RING_LEN, 16)));
	uint64_t r = RDMANY_REC(0x1234567, 0xDEADBEEF, 0);
	EXPECT((r & RDMANY_REC_VALID) && RDMANY_REC_SEQ(r) == 0x1234567 && RDMANY_REC_LEN(r) == 0xDEADBEEF && !(r & RDMANY_REC_LEN_ERROR));
	r = RDMANY_REC(0x1FFFFFFFull + 5, 7, RDMANY_REC_LEN_ERROR);
	EXPECT(RDMANY_REC_SEQ(r) == ((0x1FFFFFFFull + 5) & RDMANY_REC_SEQ_MASK) && (r & RDMANY_REC_LEN_ERROR) && RDMANY_REC_LEN(r) == 7);
	/* the head's flags are distinct bits beside the sequence; the tail holds the immediate and its flags */
	EXPECT(RDMANY_REC_IMM == 1ull << 62 && !(RDMANY_REC_IMM & (RDMANY_REC_VALID | RDMANY_REC_EAGER | RDMANY_REC_LEN_ERROR)));
	EXPECT(!(RDMANY_REC(RDMANY_REC_SEQ_MASK, 0xFFFFFFFFu, 0) & RDMANY_REC_IMM));
	r = RDMANY_REC(9, 4096, RDMANY_REC_IMM | RDMANY_REC_EAGER);
	EXPECT((r & RDMANY_REC_IMM) && (r & RDMANY_REC_EAGER) && RDMANY_REC_SEQ(r) == 9 && RDMANY_REC_LEN(r) == 4096);
	uint64_t t = RDMANY_TAIL(0xA1B2C3D4u, RDMANY_TAIL_WRITE);
	EXPECT(RDMANY_TAIL_IMM(t) == 0xA1B2C3D4u && RDMANY_TAIL_FLAGS(t) == RDMANY_TAIL_WRITE && t == 0x00000001A1B2C3D4ull);
	EXPECT(RDMANY_TAIL_FLAGS(RDMANY_TAIL(0xFFFFFFFFu, 0)) == 0 && !(RDMANY_TAIL_KNOWN & ~RDMANY_TAIL_WRITE));
	uint64_t c = RDMANY_CRED(2049, 0x1FFC000, RDMANY_MSG_MAX);
	EXPECT((c & RDMANY_CRED_VALID) && RDMANY_CRED_SEQ(c) == (2049 & 0x7FF) && RDMANY_CRED_OFF(c) == 0x1FFC000 && RDMANY_CRED_CAP(c) == RDMANY_MSG_MAX);
	c = RDMANY_CRED(1, 0x7FFFFFC0ull, RDMANY_CRED_CAP_MAX);
	EXPECT(RDMANY_CRED_OFF(c) == 0x7FFFFFC0ull && RDMANY_CRED_CAP(c) == RDMANY_CRED_CAP_MAX && RDMANY_CRED_SEQ(c) == 1);
	/* a slot left from one lap earlier never matches the expected sequence */
	for (uint64_t n = 1; n < 5000; n++) {
		EXPECT(RDMANY_CRED_SEQ(RDMANY_CRED(n, 0x4000, 1)) != ((n + RDMANY_RING_LEN) & RDMANY_CRED_SEQ_MASK));
	}
	EXPECT(RDMANY_WINDOW_OFFSET(0, 25) == 0x2000000ull && RDMANY_CTL_PEER(1, RDMANY_PEER_RX_CTRL) == 0x130);
	check_crc32c();
	check_tbfault_random();
	printf(failures ? "test_layout: %d FAILED\n" : "test_layout: ok\n", failures);
	return failures != 0;
}
