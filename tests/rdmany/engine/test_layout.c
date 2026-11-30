// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/* test_layout - structure layouts and wire encodings (no backend needed). */
#include <stddef.h>
#include <stdio.h>

#include <infiniband/verbs.h>

#include "rdmany/ctlpage.h"
#include "rdmany/transport.h"

static int failures;
#define EXPECT(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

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
	EXPECT(RDMANY_CH_REC + 8 * RDMANY_RING_LEN == RDMANY_CH_CRED);
	EXPECT(RDMANY_CH_CRED + 8 * RDMANY_RING_LEN == RDMANY_SLOT_SIZE);
	EXPECT((RDMANY_NCHAN + 1) * RDMANY_SLOT_SIZE == RDMANY_BLOCK_SIZE);
	uint64_t r = RDMANY_REC(0x1234567, 0xDEADBEEF, 0);
	EXPECT((r & RDMANY_REC_VALID) && RDMANY_REC_SEQ(r) == 0x1234567 && RDMANY_REC_LEN(r) == 0xDEADBEEF && !(r & RDMANY_REC_LEN_ERROR));
	r = RDMANY_REC(0x1FFFFFFFull + 5, 7, RDMANY_REC_LEN_ERROR);
	EXPECT(RDMANY_REC_SEQ(r) == ((0x1FFFFFFFull + 5) & RDMANY_REC_SEQ_MASK) && (r & RDMANY_REC_LEN_ERROR) && RDMANY_REC_LEN(r) == 7);
	uint64_t c = RDMANY_CRED(2049, 0x1FFC000, RDMANY_MSG_MAX);
	EXPECT((c & RDMANY_CRED_VALID) && RDMANY_CRED_SEQ(c) == (2049 & 0x7FF) && RDMANY_CRED_OFF(c) == 0x1FFC000 && RDMANY_CRED_CAP(c) == RDMANY_MSG_MAX);
	c = RDMANY_CRED(1, 0x7FFFFFC0ull, RDMANY_CRED_CAP_MAX);
	EXPECT(RDMANY_CRED_OFF(c) == 0x7FFFFFC0ull && RDMANY_CRED_CAP(c) == RDMANY_CRED_CAP_MAX && RDMANY_CRED_SEQ(c) == 1);
	/* a slot left from one lap earlier never matches the expected sequence */
	for (uint64_t n = 1; n < 5000; n++) {
		EXPECT(RDMANY_CRED_SEQ(RDMANY_CRED(n, 0x4000, 1)) != ((n + RDMANY_RING_LEN) & RDMANY_CRED_SEQ_MASK));
	}
	EXPECT(RDMANY_WINDOW_OFFSET(0, 25) == 0x2000000ull && RDMANY_CTL_PEER(1, RDMANY_PEER_RX_CTRL) == 0x130);
	printf(failures ? "test_layout: %d FAILED\n" : "test_layout: ok\n", failures);
	return failures != 0;
}
