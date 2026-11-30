/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * layout_dump: one line per fact, "name value", for the public structures
 * and constants that a program built against another copy of
 * <infiniband/verbs.h> depends on: sizes and member offsets, and the values
 * of the enumerators programs pass. Built three times, against rdma-core
 * 61.0's header, the project's own copy (rdmany/include/infiniband/verbs.h)
 * and the SDK's, its outputs are compared line by line. It calls no
 * library function and needs nothing at link time.
 *
 * Only names that all three copies have are used. Define on the command
 * line to leave out what a copy lacks:
 *   LAYOUT_NO_COMP_CHANNEL   struct ibv_comp_channel (the project's copy
 *                            only declares it)
 *   LAYOUT_NO_PORT_ATTR_EX   ibv_port_attr's port_cap_flags2 and
 *                            active_speed_ex (newer members)
 */
#include <stddef.h>
#include <stdio.h>

#include <infiniband/verbs.h>

#define SIZE(name, type)                                                       \
	printf("size.%s %zu\n", name, sizeof(type))
#define OFF(name, type, member)                                                \
	printf("offset.%s.%s %zu\n", name, #member, offsetof(type, member))
#define VAL(e) printf("%s %lld\n", #e, (long long)(e))

static void dump_context(void)
{
	SIZE("ibv_context", struct ibv_context);
	OFF("ibv_context", struct ibv_context, device);
	OFF("ibv_context", struct ibv_context, ops);
	OFF("ibv_context", struct ibv_context, ops.poll_cq);
	OFF("ibv_context", struct ibv_context, ops.req_notify_cq);
	OFF("ibv_context", struct ibv_context, ops.post_send);
	OFF("ibv_context", struct ibv_context, ops.post_recv);
	OFF("ibv_context", struct ibv_context, cmd_fd);
	OFF("ibv_context", struct ibv_context, async_fd);
	OFF("ibv_context", struct ibv_context, num_comp_vectors);
	OFF("ibv_context", struct ibv_context, mutex);
	OFF("ibv_context", struct ibv_context, abi_compat);
	SIZE("ibv_context_ops", struct ibv_context_ops);

	SIZE("ibv_device", struct ibv_device);
	OFF("ibv_device", struct ibv_device, node_type);
	OFF("ibv_device", struct ibv_device, transport_type);
	OFF("ibv_device", struct ibv_device, name);
	OFF("ibv_device", struct ibv_device, dev_name);
	OFF("ibv_device", struct ibv_device, dev_path);
	OFF("ibv_device", struct ibv_device, ibdev_path);

#ifndef LAYOUT_NO_COMP_CHANNEL
	SIZE("ibv_comp_channel", struct ibv_comp_channel);
	OFF("ibv_comp_channel", struct ibv_comp_channel, context);
	OFF("ibv_comp_channel", struct ibv_comp_channel, fd);
	OFF("ibv_comp_channel", struct ibv_comp_channel, refcnt);
#endif
}

static void dump_objects(void)
{
	SIZE("ibv_pd", struct ibv_pd);
	OFF("ibv_pd", struct ibv_pd, context);
	OFF("ibv_pd", struct ibv_pd, handle);

	SIZE("ibv_mr", struct ibv_mr);
	OFF("ibv_mr", struct ibv_mr, context);
	OFF("ibv_mr", struct ibv_mr, pd);
	OFF("ibv_mr", struct ibv_mr, addr);
	OFF("ibv_mr", struct ibv_mr, length);
	OFF("ibv_mr", struct ibv_mr, handle);
	OFF("ibv_mr", struct ibv_mr, lkey);
	OFF("ibv_mr", struct ibv_mr, rkey);

	SIZE("ibv_cq", struct ibv_cq);
	OFF("ibv_cq", struct ibv_cq, context);
	OFF("ibv_cq", struct ibv_cq, channel);
	OFF("ibv_cq", struct ibv_cq, cq_context);
	OFF("ibv_cq", struct ibv_cq, handle);
	OFF("ibv_cq", struct ibv_cq, cqe);
	OFF("ibv_cq", struct ibv_cq, mutex);
	OFF("ibv_cq", struct ibv_cq, cond);
	OFF("ibv_cq", struct ibv_cq, comp_events_completed);
	OFF("ibv_cq", struct ibv_cq, async_events_completed);

	SIZE("ibv_qp", struct ibv_qp);
	OFF("ibv_qp", struct ibv_qp, context);
	OFF("ibv_qp", struct ibv_qp, qp_context);
	OFF("ibv_qp", struct ibv_qp, pd);
	OFF("ibv_qp", struct ibv_qp, send_cq);
	OFF("ibv_qp", struct ibv_qp, recv_cq);
	OFF("ibv_qp", struct ibv_qp, srq);
	OFF("ibv_qp", struct ibv_qp, handle);
	OFF("ibv_qp", struct ibv_qp, qp_num);
	OFF("ibv_qp", struct ibv_qp, state);
	OFF("ibv_qp", struct ibv_qp, qp_type);
	OFF("ibv_qp", struct ibv_qp, mutex);
	OFF("ibv_qp", struct ibv_qp, cond);
	OFF("ibv_qp", struct ibv_qp, events_completed);
}

static void dump_work_requests(void)
{
	SIZE("ibv_sge", struct ibv_sge);
	OFF("ibv_sge", struct ibv_sge, addr);
	OFF("ibv_sge", struct ibv_sge, length);
	OFF("ibv_sge", struct ibv_sge, lkey);

	SIZE("ibv_send_wr", struct ibv_send_wr);
	OFF("ibv_send_wr", struct ibv_send_wr, wr_id);
	OFF("ibv_send_wr", struct ibv_send_wr, next);
	OFF("ibv_send_wr", struct ibv_send_wr, sg_list);
	OFF("ibv_send_wr", struct ibv_send_wr, num_sge);
	OFF("ibv_send_wr", struct ibv_send_wr, opcode);
	OFF("ibv_send_wr", struct ibv_send_wr, send_flags);
	OFF("ibv_send_wr", struct ibv_send_wr, imm_data);
	OFF("ibv_send_wr", struct ibv_send_wr, wr);
	OFF("ibv_send_wr", struct ibv_send_wr, wr.rdma.remote_addr);
	OFF("ibv_send_wr", struct ibv_send_wr, wr.rdma.rkey);
	OFF("ibv_send_wr", struct ibv_send_wr, wr.ud.ah);
	OFF("ibv_send_wr", struct ibv_send_wr, wr.ud.remote_qpn);
	OFF("ibv_send_wr", struct ibv_send_wr, wr.ud.remote_qkey);
	OFF("ibv_send_wr", struct ibv_send_wr, qp_type);
	OFF("ibv_send_wr", struct ibv_send_wr, bind_mw);
	OFF("ibv_send_wr", struct ibv_send_wr, tso);

	SIZE("ibv_recv_wr", struct ibv_recv_wr);
	OFF("ibv_recv_wr", struct ibv_recv_wr, wr_id);
	OFF("ibv_recv_wr", struct ibv_recv_wr, next);
	OFF("ibv_recv_wr", struct ibv_recv_wr, sg_list);
	OFF("ibv_recv_wr", struct ibv_recv_wr, num_sge);

	SIZE("ibv_wc", struct ibv_wc);
	OFF("ibv_wc", struct ibv_wc, wr_id);
	OFF("ibv_wc", struct ibv_wc, status);
	OFF("ibv_wc", struct ibv_wc, opcode);
	OFF("ibv_wc", struct ibv_wc, vendor_err);
	OFF("ibv_wc", struct ibv_wc, byte_len);
	OFF("ibv_wc", struct ibv_wc, imm_data);
	OFF("ibv_wc", struct ibv_wc, qp_num);
	OFF("ibv_wc", struct ibv_wc, src_qp);
	OFF("ibv_wc", struct ibv_wc, wc_flags);
	OFF("ibv_wc", struct ibv_wc, pkey_index);
	OFF("ibv_wc", struct ibv_wc, slid);
	OFF("ibv_wc", struct ibv_wc, sl);
	OFF("ibv_wc", struct ibv_wc, dlid_path_bits);
}

static void dump_qp_attrs(void)
{
	SIZE("ibv_qp_cap", struct ibv_qp_cap);
	OFF("ibv_qp_cap", struct ibv_qp_cap, max_send_wr);
	OFF("ibv_qp_cap", struct ibv_qp_cap, max_recv_wr);
	OFF("ibv_qp_cap", struct ibv_qp_cap, max_send_sge);
	OFF("ibv_qp_cap", struct ibv_qp_cap, max_recv_sge);
	OFF("ibv_qp_cap", struct ibv_qp_cap, max_inline_data);

	SIZE("ibv_qp_init_attr", struct ibv_qp_init_attr);
	OFF("ibv_qp_init_attr", struct ibv_qp_init_attr, qp_context);
	OFF("ibv_qp_init_attr", struct ibv_qp_init_attr, send_cq);
	OFF("ibv_qp_init_attr", struct ibv_qp_init_attr, recv_cq);
	OFF("ibv_qp_init_attr", struct ibv_qp_init_attr, srq);
	OFF("ibv_qp_init_attr", struct ibv_qp_init_attr, cap);
	OFF("ibv_qp_init_attr", struct ibv_qp_init_attr, qp_type);
	OFF("ibv_qp_init_attr", struct ibv_qp_init_attr, sq_sig_all);

	SIZE("ibv_global_route", struct ibv_global_route);
	OFF("ibv_global_route", struct ibv_global_route, dgid);
	OFF("ibv_global_route", struct ibv_global_route, flow_label);
	OFF("ibv_global_route", struct ibv_global_route, sgid_index);
	OFF("ibv_global_route", struct ibv_global_route, hop_limit);
	OFF("ibv_global_route", struct ibv_global_route, traffic_class);

	SIZE("ibv_ah_attr", struct ibv_ah_attr);
	OFF("ibv_ah_attr", struct ibv_ah_attr, grh);
	OFF("ibv_ah_attr", struct ibv_ah_attr, dlid);
	OFF("ibv_ah_attr", struct ibv_ah_attr, sl);
	OFF("ibv_ah_attr", struct ibv_ah_attr, src_path_bits);
	OFF("ibv_ah_attr", struct ibv_ah_attr, static_rate);
	OFF("ibv_ah_attr", struct ibv_ah_attr, is_global);
	OFF("ibv_ah_attr", struct ibv_ah_attr, port_num);

	SIZE("ibv_qp_attr", struct ibv_qp_attr);
	OFF("ibv_qp_attr", struct ibv_qp_attr, qp_state);
	OFF("ibv_qp_attr", struct ibv_qp_attr, cur_qp_state);
	OFF("ibv_qp_attr", struct ibv_qp_attr, path_mtu);
	OFF("ibv_qp_attr", struct ibv_qp_attr, path_mig_state);
	OFF("ibv_qp_attr", struct ibv_qp_attr, qkey);
	OFF("ibv_qp_attr", struct ibv_qp_attr, rq_psn);
	OFF("ibv_qp_attr", struct ibv_qp_attr, sq_psn);
	OFF("ibv_qp_attr", struct ibv_qp_attr, dest_qp_num);
	OFF("ibv_qp_attr", struct ibv_qp_attr, qp_access_flags);
	OFF("ibv_qp_attr", struct ibv_qp_attr, cap);
	OFF("ibv_qp_attr", struct ibv_qp_attr, ah_attr);
	OFF("ibv_qp_attr", struct ibv_qp_attr, alt_ah_attr);
	OFF("ibv_qp_attr", struct ibv_qp_attr, pkey_index);
	OFF("ibv_qp_attr", struct ibv_qp_attr, alt_pkey_index);
	OFF("ibv_qp_attr", struct ibv_qp_attr, en_sqd_async_notify);
	OFF("ibv_qp_attr", struct ibv_qp_attr, sq_draining);
	OFF("ibv_qp_attr", struct ibv_qp_attr, max_rd_atomic);
	OFF("ibv_qp_attr", struct ibv_qp_attr, max_dest_rd_atomic);
	OFF("ibv_qp_attr", struct ibv_qp_attr, min_rnr_timer);
	OFF("ibv_qp_attr", struct ibv_qp_attr, port_num);
	OFF("ibv_qp_attr", struct ibv_qp_attr, timeout);
	OFF("ibv_qp_attr", struct ibv_qp_attr, retry_cnt);
	OFF("ibv_qp_attr", struct ibv_qp_attr, rnr_retry);
	OFF("ibv_qp_attr", struct ibv_qp_attr, alt_port_num);
	OFF("ibv_qp_attr", struct ibv_qp_attr, alt_timeout);
	OFF("ibv_qp_attr", struct ibv_qp_attr, rate_limit);
}

static void dump_device_attrs(void)
{
	SIZE("ibv_port_attr", struct ibv_port_attr);
	OFF("ibv_port_attr", struct ibv_port_attr, state);
	OFF("ibv_port_attr", struct ibv_port_attr, max_mtu);
	OFF("ibv_port_attr", struct ibv_port_attr, active_mtu);
	OFF("ibv_port_attr", struct ibv_port_attr, gid_tbl_len);
	OFF("ibv_port_attr", struct ibv_port_attr, port_cap_flags);
	OFF("ibv_port_attr", struct ibv_port_attr, max_msg_sz);
	OFF("ibv_port_attr", struct ibv_port_attr, pkey_tbl_len);
	OFF("ibv_port_attr", struct ibv_port_attr, lid);
	OFF("ibv_port_attr", struct ibv_port_attr, sm_lid);
	OFF("ibv_port_attr", struct ibv_port_attr, lmc);
	OFF("ibv_port_attr", struct ibv_port_attr, max_vl_num);
	OFF("ibv_port_attr", struct ibv_port_attr, active_width);
	OFF("ibv_port_attr", struct ibv_port_attr, active_speed);
	OFF("ibv_port_attr", struct ibv_port_attr, phys_state);
	OFF("ibv_port_attr", struct ibv_port_attr, link_layer);
	OFF("ibv_port_attr", struct ibv_port_attr, flags);
#ifndef LAYOUT_NO_PORT_ATTR_EX
	OFF("ibv_port_attr", struct ibv_port_attr, port_cap_flags2);
	OFF("ibv_port_attr", struct ibv_port_attr, active_speed_ex);
#endif

	SIZE("ibv_device_attr", struct ibv_device_attr);
	OFF("ibv_device_attr", struct ibv_device_attr, fw_ver);
	OFF("ibv_device_attr", struct ibv_device_attr, node_guid);
	OFF("ibv_device_attr", struct ibv_device_attr, sys_image_guid);
	OFF("ibv_device_attr", struct ibv_device_attr, max_mr_size);
	OFF("ibv_device_attr", struct ibv_device_attr, page_size_cap);
	OFF("ibv_device_attr", struct ibv_device_attr, vendor_id);
	OFF("ibv_device_attr", struct ibv_device_attr, max_qp);
	OFF("ibv_device_attr", struct ibv_device_attr, max_qp_wr);
	OFF("ibv_device_attr", struct ibv_device_attr, device_cap_flags);
	OFF("ibv_device_attr", struct ibv_device_attr, max_sge);
	OFF("ibv_device_attr", struct ibv_device_attr, max_cq);
	OFF("ibv_device_attr", struct ibv_device_attr, max_cqe);
	OFF("ibv_device_attr", struct ibv_device_attr, max_mr);
	OFF("ibv_device_attr", struct ibv_device_attr, max_pd);
	OFF("ibv_device_attr", struct ibv_device_attr, max_qp_rd_atom);
	OFF("ibv_device_attr", struct ibv_device_attr, atomic_cap);
	OFF("ibv_device_attr", struct ibv_device_attr, max_srq);
	OFF("ibv_device_attr", struct ibv_device_attr, max_pkeys);
	OFF("ibv_device_attr", struct ibv_device_attr, local_ca_ack_delay);
	OFF("ibv_device_attr", struct ibv_device_attr, phys_port_cnt);

	SIZE("ibv_gid", union ibv_gid);
	OFF("ibv_gid", union ibv_gid, raw);
	OFF("ibv_gid", union ibv_gid, global.subnet_prefix);
	OFF("ibv_gid", union ibv_gid, global.interface_id);
}

static void dump_values(void)
{
	VAL(IBV_QPT_RC);
	VAL(IBV_QPT_UC);
	VAL(IBV_QPT_UD);
	VAL(IBV_QPT_RAW_PACKET);
	VAL(IBV_QPT_XRC_SEND);
	VAL(IBV_QPT_XRC_RECV);
	VAL(IBV_QPT_DRIVER);

	VAL(IBV_QPS_RESET);
	VAL(IBV_QPS_INIT);
	VAL(IBV_QPS_RTR);
	VAL(IBV_QPS_RTS);
	VAL(IBV_QPS_SQD);
	VAL(IBV_QPS_SQE);
	VAL(IBV_QPS_ERR);
	VAL(IBV_QPS_UNKNOWN);

	VAL(IBV_QP_STATE);
	VAL(IBV_QP_CUR_STATE);
	VAL(IBV_QP_EN_SQD_ASYNC_NOTIFY);
	VAL(IBV_QP_ACCESS_FLAGS);
	VAL(IBV_QP_PKEY_INDEX);
	VAL(IBV_QP_PORT);
	VAL(IBV_QP_QKEY);
	VAL(IBV_QP_AV);
	VAL(IBV_QP_PATH_MTU);
	VAL(IBV_QP_TIMEOUT);
	VAL(IBV_QP_RETRY_CNT);
	VAL(IBV_QP_RNR_RETRY);
	VAL(IBV_QP_RQ_PSN);
	VAL(IBV_QP_MAX_QP_RD_ATOMIC);
	VAL(IBV_QP_ALT_PATH);
	VAL(IBV_QP_MIN_RNR_TIMER);
	VAL(IBV_QP_SQ_PSN);
	VAL(IBV_QP_MAX_DEST_RD_ATOMIC);
	VAL(IBV_QP_PATH_MIG_STATE);
	VAL(IBV_QP_CAP);
	VAL(IBV_QP_DEST_QPN);
	VAL(IBV_QP_RATE_LIMIT);

	VAL(IBV_WR_RDMA_WRITE);
	VAL(IBV_WR_RDMA_WRITE_WITH_IMM);
	VAL(IBV_WR_SEND);
	VAL(IBV_WR_SEND_WITH_IMM);
	VAL(IBV_WR_RDMA_READ);

	VAL(IBV_SEND_FENCE);
	VAL(IBV_SEND_SIGNALED);
	VAL(IBV_SEND_SOLICITED);
	VAL(IBV_SEND_INLINE);
	VAL(IBV_SEND_IP_CSUM);

	VAL(IBV_WC_SUCCESS);
	VAL(IBV_WC_LOC_LEN_ERR);
	VAL(IBV_WC_LOC_QP_OP_ERR);
	VAL(IBV_WC_LOC_PROT_ERR);
	VAL(IBV_WC_WR_FLUSH_ERR);
	VAL(IBV_WC_REM_INV_REQ_ERR);
	VAL(IBV_WC_REM_ACCESS_ERR);
	VAL(IBV_WC_REM_OP_ERR);
	VAL(IBV_WC_RETRY_EXC_ERR);
	VAL(IBV_WC_RNR_RETRY_EXC_ERR);
	VAL(IBV_WC_FATAL_ERR);
	VAL(IBV_WC_GENERAL_ERR);

	VAL(IBV_WC_SEND);
	VAL(IBV_WC_RDMA_WRITE);
	VAL(IBV_WC_RDMA_READ);
	VAL(IBV_WC_RECV);
	VAL(IBV_WC_RECV_RDMA_WITH_IMM);

	VAL(IBV_ACCESS_LOCAL_WRITE);
	VAL(IBV_ACCESS_REMOTE_WRITE);
	VAL(IBV_ACCESS_REMOTE_READ);
	VAL(IBV_ACCESS_REMOTE_ATOMIC);
	VAL(IBV_ACCESS_MW_BIND);
	VAL(IBV_ACCESS_ZERO_BASED);
	VAL(IBV_ACCESS_ON_DEMAND);
	VAL(IBV_ACCESS_HUGETLB);
	VAL(IBV_ACCESS_RELAXED_ORDERING);

	VAL(IBV_PORT_DOWN);
	VAL(IBV_PORT_ACTIVE);

	VAL(IBV_MTU_256);
	VAL(IBV_MTU_512);
	VAL(IBV_MTU_1024);
	VAL(IBV_MTU_2048);
	VAL(IBV_MTU_4096);

	VAL(IBV_LINK_LAYER_UNSPECIFIED);
	VAL(IBV_LINK_LAYER_INFINIBAND);
	VAL(IBV_LINK_LAYER_ETHERNET);

	VAL(IBV_NODE_CA);
	VAL(IBV_TRANSPORT_IB);

	VAL(IBV_SYSFS_NAME_MAX);
	VAL(IBV_SYSFS_PATH_MAX);
}

int main(void)
{
	dump_context();
	dump_objects();
	dump_work_requests();
	dump_qp_attrs();
	dump_device_attrs();
	dump_values();
	return 0;
}
