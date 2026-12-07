/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rcm_abi.h - the commands librdmacm writes to the Linux kernel's connection manager (the `ucma` interface,
 * ABI version 4), as this project's manager answers them in user space.
 *
 * The layouts are the kernel's stable user interface, the one librdmacm's own `rdma_cma_abi.h` describes; they
 * are written out here so that the manager builds with no rdma-core tree at all (the engine's suite). The sizes
 * are checked below; rdma-core/linux/build-rdmacm.sh also checks every offset against rdma-core's header.
 * Addresses are the host's own `struct sockaddr_*`: no kernel stands behind the interface, so nothing is
 * translated (on a Mac they have a length byte; librdmacm and the manager both use them as they are).
 */
#ifndef RCM_ABI_H
#define RCM_ABI_H

#include <stdint.h>
#include <netinet/in.h>
#include <sys/socket.h>

#define RCM_ABI_VERSION		4
#define RCM_MAX_PRIVATE_DATA	256

enum {
	RCM_CMD_CREATE_ID,
	RCM_CMD_DESTROY_ID,
	RCM_CMD_BIND_IP,
	RCM_CMD_RESOLVE_IP,
	RCM_CMD_RESOLVE_ROUTE,
	RCM_CMD_QUERY_ROUTE,
	RCM_CMD_CONNECT,
	RCM_CMD_LISTEN,
	RCM_CMD_ACCEPT,
	RCM_CMD_REJECT,
	RCM_CMD_DISCONNECT,
	RCM_CMD_INIT_QP_ATTR,
	RCM_CMD_GET_EVENT,
	RCM_CMD_GET_OPTION,
	RCM_CMD_SET_OPTION,
	RCM_CMD_NOTIFY,
	RCM_CMD_JOIN_IP_MCAST,
	RCM_CMD_LEAVE_MCAST,
	RCM_CMD_MIGRATE_ID,
	RCM_CMD_QUERY,
	RCM_CMD_BIND,
	RCM_CMD_RESOLVE_ADDR,
	RCM_CMD_JOIN_MCAST,
	RCM_CMD_RESOLVE_IB_SERVICE,
	RCM_CMD_WRITE_CM_EVENT,
};

enum { RCM_QUERY_ADDR, RCM_QUERY_PATH, RCM_QUERY_GID, RCM_QUERY_IB_SERVICE };

/* rdma_cm's event numbers (enum rdma_cm_event_type) */
enum {
	RCM_EV_ADDR_RESOLVED,
	RCM_EV_ADDR_ERROR,
	RCM_EV_ROUTE_RESOLVED,
	RCM_EV_ROUTE_ERROR,
	RCM_EV_CONNECT_REQUEST,
	RCM_EV_CONNECT_RESPONSE,
	RCM_EV_CONNECT_ERROR,
	RCM_EV_UNREACHABLE,
	RCM_EV_REJECTED,
	RCM_EV_ESTABLISHED,
	RCM_EV_DISCONNECTED,
	RCM_EV_DEVICE_REMOVAL,
	RCM_EV_MULTICAST_JOIN,
	RCM_EV_MULTICAST_ERROR,
	RCM_EV_ADDR_CHANGE,
	RCM_EV_TIMEWAIT_EXIT,
};

/* rdma_cm's port spaces (enum rdma_ucm_port_space) */
enum { RCM_PS_IPOIB = 0x0002, RCM_PS_IB = 0x013F, RCM_PS_TCP = 0x0106, RCM_PS_UDP = 0x0111 };

struct rcm_hdr {
	uint32_t cmd;
	uint16_t in;
	uint16_t out;
};

struct rcm_create_id {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint64_t uid;
	uint64_t response;
	uint16_t ps;
	uint8_t qp_type;
	uint8_t reserved[5];
};

struct rcm_create_id_resp { uint32_t id; };

struct rcm_destroy_id {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint64_t response;
	uint32_t id;
	uint32_t reserved;
};

struct rcm_destroy_id_resp { uint32_t events_reported; };

struct rcm_bind_ip {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint64_t response;
	struct sockaddr_in6 addr;
	uint32_t id;
};

struct rcm_bind {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint32_t id;
	uint16_t addr_size;
	uint16_t reserved;
	struct sockaddr_storage addr;
};

struct rcm_resolve_ip {
	uint32_t cmd; uint16_t in; uint16_t out;
	struct sockaddr_in6 src_addr;
	struct sockaddr_in6 dst_addr;
	uint32_t id;
	uint32_t timeout_ms;
};

struct rcm_resolve_addr {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint32_t id;
	uint32_t timeout_ms;
	uint16_t src_size;
	uint16_t dst_size;
	uint32_t reserved;
	struct sockaddr_storage src_addr;
	struct sockaddr_storage dst_addr;
};

struct rcm_resolve_route {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint32_t id;
	uint32_t timeout_ms;
};

struct rcm_query {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint64_t response;
	uint32_t id;
	uint32_t option;
};

/* struct ib_user_path_rec: multi-byte fields big-endian */
struct rcm_path_rec {
	uint8_t dgid[16];
	uint8_t sgid[16];
	uint16_t dlid;
	uint16_t slid;
	uint32_t raw_traffic;
	uint32_t flow_label;
	uint32_t reversible;
	uint32_t mtu;
	uint16_t pkey;
	uint8_t hop_limit;
	uint8_t traffic_class;
	uint8_t numb_path;
	uint8_t sl;
	uint8_t mtu_selector;
	uint8_t rate_selector;
	uint8_t rate;
	uint8_t packet_life_time_selector;
	uint8_t packet_life_time;
	uint8_t preference;
};

struct rcm_query_route_resp {
	uint64_t node_guid;		/* big-endian */
	struct rcm_path_rec ib_route[2];
	struct sockaddr_in6 src_addr;
	struct sockaddr_in6 dst_addr;
	uint32_t num_paths;
	uint8_t port_num;
	uint8_t reserved[3];
	uint32_t ibdev_index;
	uint32_t reserved1;
};

struct rcm_query_addr_resp {
	uint64_t node_guid;		/* big-endian */
	uint8_t port_num;
	uint8_t reserved;
	uint16_t pkey;			/* big-endian */
	uint16_t src_size;
	uint16_t dst_size;
	struct sockaddr_storage src_addr;
	struct sockaddr_storage dst_addr;
	uint32_t ibdev_index;
	uint32_t reserved1;
};

struct rcm_query_path_resp {
	uint32_t num_paths;
	uint32_t reserved;
	/* struct ibv_path_data path_data[], none given */
};

struct rcm_conn_param {
	uint32_t qp_num;
	uint32_t reserved;
	uint8_t private_data[RCM_MAX_PRIVATE_DATA];
	uint8_t private_data_len;
	uint8_t srq;
	uint8_t responder_resources;
	uint8_t initiator_depth;
	uint8_t flow_control;
	uint8_t retry_count;
	uint8_t rnr_retry_count;
	uint8_t valid;
};

/* struct ib_uverbs_ah_attr */
struct rcm_ah_attr {
	uint8_t dgid[16];
	uint32_t flow_label;
	uint8_t sgid_index;
	uint8_t hop_limit;
	uint8_t traffic_class;
	uint8_t reserved0;
	uint16_t dlid;
	uint8_t sl;
	uint8_t src_path_bits;
	uint8_t static_rate;
	uint8_t is_global;
	uint8_t port_num;
	uint8_t reserved;
};

struct rcm_ud_param {
	uint32_t qp_num;
	uint32_t qkey;
	struct rcm_ah_attr ah_attr;
	uint8_t private_data[RCM_MAX_PRIVATE_DATA];
	uint8_t private_data_len;
	uint8_t reserved[7];
	uint8_t reserved2[4];
};

struct rcm_ece { uint32_t vendor_id; uint32_t attr_mod; };

struct rcm_connect {
	uint32_t cmd; uint16_t in; uint16_t out;
	struct rcm_conn_param conn_param;
	uint32_t id;
	uint32_t reserved;
	struct rcm_ece ece;
};

struct rcm_listen {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint32_t id;
	uint32_t backlog;
};

struct rcm_accept {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint64_t uid;
	struct rcm_conn_param conn_param;
	uint32_t id;
	uint32_t reserved;
	struct rcm_ece ece;
};

struct rcm_reject {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint32_t id;
	uint8_t private_data_len;
	uint8_t reason;
	uint8_t reserved[2];
	uint8_t private_data[RCM_MAX_PRIVATE_DATA];
};

struct rcm_disconnect {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint32_t id;
};

struct rcm_init_qp_attr {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint64_t response;
	uint32_t id;
	uint32_t qp_state;
};

/* struct ib_uverbs_qp_attr */
struct rcm_qp_attr {
	uint32_t qp_attr_mask;
	uint32_t qp_state;
	uint32_t cur_qp_state;
	uint32_t path_mtu;
	uint32_t path_mig_state;
	uint32_t qkey;
	uint32_t rq_psn;
	uint32_t sq_psn;
	uint32_t dest_qp_num;
	uint32_t qp_access_flags;
	struct rcm_ah_attr ah_attr;
	struct rcm_ah_attr alt_ah_attr;
	uint32_t max_send_wr;
	uint32_t max_recv_wr;
	uint32_t max_send_sge;
	uint32_t max_recv_sge;
	uint32_t max_inline_data;
	uint16_t pkey_index;
	uint16_t alt_pkey_index;
	uint8_t en_sqd_async_notify;
	uint8_t sq_draining;
	uint8_t max_rd_atomic;
	uint8_t max_dest_rd_atomic;
	uint8_t min_rnr_timer;
	uint8_t port_num;
	uint8_t timeout;
	uint8_t retry_cnt;
	uint8_t rnr_retry;
	uint8_t alt_port_num;
	uint8_t alt_timeout;
	uint8_t reserved[5];
};

struct rcm_notify {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint32_t id;
	uint32_t event;
};

struct rcm_join_ip_mcast {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint64_t response;
	uint64_t uid;
	struct sockaddr_in6 addr;
	uint32_t id;
};

struct rcm_join_mcast {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint64_t response;
	uint64_t uid;
	uint32_t id;
	uint16_t addr_size;
	uint16_t join_flags;
	struct sockaddr_storage addr;
};

struct rcm_get_event {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint64_t response;
};

struct rcm_event_resp {
	uint64_t uid;
	uint32_t id;
	uint32_t event;
	uint32_t status;
	union {
		struct rcm_conn_param conn;
		struct rcm_ud_param ud;
		uint32_t arg32[2];
	} param;
	struct rcm_ece ece;
};

struct rcm_set_option {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint64_t optval;
	uint32_t id;
	uint32_t level;
	uint32_t optname;
	uint32_t optlen;
};

struct rcm_migrate_id {
	uint32_t cmd; uint16_t in; uint16_t out;
	uint64_t response;
	uint32_t id;
	uint32_t fd;
};

struct rcm_migrate_resp { uint32_t events_reported; };

/* The sizes of the kernel's interface (checked against rdma-core's header, offsets included, by the build). */
_Static_assert(sizeof(struct rcm_create_id) == 32, "create_id");
_Static_assert(sizeof(struct rcm_destroy_id) == 24, "destroy_id");
_Static_assert(sizeof(struct rcm_bind_ip) == 48, "bind_ip");
_Static_assert(sizeof(struct rcm_bind) == 144, "bind");
_Static_assert(sizeof(struct rcm_resolve_ip) == 72, "resolve_ip");
_Static_assert(sizeof(struct rcm_resolve_addr) == 280, "resolve_addr");
_Static_assert(sizeof(struct rcm_resolve_route) == 16, "resolve_route");
_Static_assert(sizeof(struct rcm_query) == 24, "query");
_Static_assert(sizeof(struct rcm_path_rec) == 64, "path_rec");
_Static_assert(sizeof(struct rcm_query_route_resp) == 208, "query_route_resp");
_Static_assert(sizeof(struct rcm_query_addr_resp) == 280, "query_addr_resp");
_Static_assert(sizeof(struct rcm_conn_param) == 272, "conn_param");
_Static_assert(sizeof(struct rcm_ah_attr) == 32, "ah_attr");
_Static_assert(sizeof(struct rcm_ud_param) == 308, "ud_param");
_Static_assert(sizeof(struct rcm_connect) == 296, "connect");
_Static_assert(sizeof(struct rcm_listen) == 16, "listen");
_Static_assert(sizeof(struct rcm_accept) == 304, "accept");
_Static_assert(sizeof(struct rcm_reject) == 272, "reject");
_Static_assert(sizeof(struct rcm_disconnect) == 12, "disconnect");
_Static_assert(sizeof(struct rcm_init_qp_attr) == 24, "init_qp_attr");
_Static_assert(sizeof(struct rcm_qp_attr) == 144, "qp_attr");
_Static_assert(sizeof(struct rcm_notify) == 16, "notify");
_Static_assert(sizeof(struct rcm_join_ip_mcast) == 56, "join_ip_mcast");
_Static_assert(sizeof(struct rcm_join_mcast) == 160, "join_mcast");
_Static_assert(sizeof(struct rcm_get_event) == 16, "get_event");
_Static_assert(sizeof(struct rcm_event_resp) == 336, "event_resp");
_Static_assert(sizeof(struct rcm_set_option) == 32, "set_option");
_Static_assert(sizeof(struct rcm_migrate_id) == 24, "migrate_id");

#endif /* RCM_ABI_H */
