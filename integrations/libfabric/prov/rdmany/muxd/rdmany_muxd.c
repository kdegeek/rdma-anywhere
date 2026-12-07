// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_muxd.c - standalone pure-userspace multi-rank cable mux daemon
 * (`rdmany-muxd`) for the libfabric `rdmany` provider.
 *
 * Holds ONE real `rdmany` FI_EP_RDM endpoint (with FI_RDMANY_MUX=off,
 * automatically inheriting Track A multi-cable aggregation, HMAC cable proof,
 * Stage R2, and cross-OS FI_SOCKADDR_IN support) and multiplexes up to
 * RDFI_MUX_MAX_CLIENTS local ranks over per-rank anonymous/unlinked POSIX SHM
 * lock-free SPSC rings + Unix domain control sockets.
 *
 * Row-11 SIGSTOP/SIGKILL immunity:
 *   - Never blocks waiting for any client's RX ring: full rings spill to that
 *     client's private bounded overflow FIFO (32 MiB cap), while all other
 *     local and remote ranks proceed at full line rate.
 *   - SIGKILL of a client immediately closes its Unix socket (POLLHUP/EOF),
 *     reaping its slot, unmapping its SHM, freeing its overflow queue, and
 *     notifying peers of broken multi-chunk streams.
 *   - Unlinks every POSIX SHM object immediately after shm_open() so even
 *     SIGKILL of rdmany-muxd leaves 0 files in /dev/shm.
 *   - Cleanly exits after grace_ms (default 500 ms) once the last client
 *     disconnects, leaving 0 orphan daemons and 0 leftover sockets.
 */
#include "rdmany_mux.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#ifdef __linux__
#include <sys/random.h>
#endif
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <rdma/fabric.h>
#include <rdma/fi_domain.h>
#include <rdma/fi_endpoint.h>
#include <rdma/fi_cm.h>
#include <rdma/fi_errno.h>

#define MUXD_RX_SLOTS		64u
#define MUXD_TX_SLOTS		64u
#define MUXD_BUF_SIZE		(sizeof(struct rdfi_mux_hdr) + RDFI_MUX_CHUNK_MAX)
#define MUXD_MAX_PEERS		256u
#define MUXD_DEAD_VPORTS_MAX	64u
#define MUXD_RTX_MAX_NODES	128u
#define MUXD_RTX_MAX_BYTES	(8u << 20)	/* 8 MiB cable back-pressure threshold */
#define MUXD_MAX_PENDING	32u
#define MUXD_HANDSHAKE_MS	1000u

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

/* ---- dynamically loaded libfabric entry points --------------------------- */

struct lf_api {
	void *handle;
	int (*getinfo)(uint32_t version, const char *node, const char *service,
		       uint64_t flags, const struct fi_info *hints, struct fi_info **info);
	void (*freeinfo)(struct fi_info *info);
	int (*fabric)(struct fi_fabric_attr *attr, struct fid_fabric **fabric, void *context);
	const char *(*strerror)(int err);
};

static struct lf_api g_lf;

static int load_libfabric(const char *path)
{
#ifdef __APPLE__
	const char *def = "libfabric.1.dylib";
#else
	const char *def = "libfabric.so.1";
#endif
	const char *use = (path && *path) ? path : def;
	void *h = dlopen(use, RTLD_NOW | RTLD_GLOBAL);

	if (!h && use != def)
		h = dlopen(def, RTLD_NOW | RTLD_GLOBAL);
	if (!h) {
		fprintf(stderr, "rdmany-muxd: dlopen(%s) failed: %s\n", use, dlerror());
		return -ENOENT;
	}

	*(void **)&g_lf.getinfo = dlsym(h, "fi_getinfo");
	*(void **)&g_lf.freeinfo = dlsym(h, "fi_freeinfo");
	*(void **)&g_lf.fabric = dlsym(h, "fi_fabric");
	*(void **)&g_lf.strerror = dlsym(h, "fi_strerror");
	if (!g_lf.getinfo || !g_lf.freeinfo || !g_lf.fabric || !g_lf.strerror) {
		fprintf(stderr, "rdmany-muxd: missing libfabric symbols in %s\n", use);
		dlclose(h);
		return -EINVAL;
	}
	g_lf.handle = h;
	return 0;
}

/* ---- daemon state structures --------------------------------------------- */

struct muxd_ovf_node {
	struct muxd_ovf_node	*next;
	struct rdfi_mux_hdr	hdr;
	uint8_t			payload[];
};

struct muxd_client {
	bool			used;
	bool			domain_only;
	bool			overflowed;
	bool			corrupted;
	int			fd;
	uint32_t		pid;
	uint16_t		vport;		/* network byte order (0 for domain_only) */
	struct rdfi_mux_shm	*shm;
	size_t			shm_size;

	/* Daemon-private SPSC ring indexes (never read back from client-writable SHM). */
	uint64_t		d2c_head_priv;
	uint64_t		c2d_tail_priv;

	struct muxd_ovf_node	*ovf_head;
	struct muxd_ovf_node	*ovf_tail;
	size_t			ovf_bytes;
};

struct muxd_pending {
	bool			used;
	int			fd;
	uint64_t		born_ms;
	size_t			have;
	uint8_t			buf[sizeof(struct rdfi_mux_hello)];
};

struct muxd_dead_vport {
	uint16_t	vport;
	uint64_t	died_ms;
};

struct muxd_rx_slot {
	uint32_t	idx;
	uint8_t		*buf;
};

struct muxd_tx_slot {
	uint32_t		idx;
	bool			busy;
	uint8_t			*buf;
	struct rdfi_mux_hdr	hdr;
};

struct muxd_rtx_node {
	struct muxd_rtx_node	*next;
	uint32_t		target_ip;
	uint16_t		target_port;
	struct rdfi_mux_hdr	hdr;
	uint8_t			payload[];
};

struct muxd_peer {
	uint32_t	ip;		/* network byte order */
	uint16_t	port;		/* network byte order */
	fi_addr_t	fi_addr;
	bool		av_seen;	/* true once fi_cq_readfrom returned non-NOTAVAIL for this peer */
};

struct muxd_state {
	const char		*sock_path;
	const char		*lock_path;
	ino_t			sock_ino;
	int			listen_fd;
	uint32_t		grace_ms;
	uint16_t		next_vport_host;

	/* Real rdmany libfabric transport */
	struct fid_fabric	*fabric;
	struct fid_domain	*domain;
	struct fid_av		*av;
	struct fid_cq		*tx_cq;
	struct fid_cq		*rx_cq;
	struct fid_ep		*ep;
	uint32_t		host_ip;	/* network byte order */
	uint16_t		mux_port;	/* network byte order */

	/* Optional forced peer for single-IP simulation (FI_RDMANY_MUX_PEER=ip:port) */
	bool			have_forced_peer;
	uint32_t		forced_peer_ip;
	uint16_t		forced_peer_port;

	/* RDMA buffer pools */
	uint8_t			*rx_slab;
	uint8_t			*tx_slab;
	struct muxd_rx_slot	rx_slots[MUXD_RX_SLOTS];
	struct muxd_tx_slot	tx_slots[MUXD_TX_SLOTS];
	uint32_t		tx_in_flight;

	struct muxd_rtx_node	*rtx_head;
	struct muxd_rtx_node	*rtx_tail;
	uint32_t		rtx_count;
	size_t			rtx_bytes;

	struct muxd_peer	peers[MUXD_MAX_PEERS];
	uint32_t		npeers;

	struct muxd_client	clients[RDFI_MUX_MAX_CLIENTS];
	uint32_t		nclients;

	struct muxd_pending	pending[MUXD_MAX_PENDING];
	uint32_t		npending;

	struct muxd_dead_vport	dead_vports[MUXD_DEAD_VPORTS_MAX];
	uint32_t		dead_vport_pos;

	uint64_t		last_active_ms;
	uint64_t		idle_since_ms;
};

static void make_sa(struct sockaddr_in *sa, uint32_t ip_net, uint16_t port_net)
{
	memset(sa, 0, sizeof(*sa));
#ifdef __APPLE__
	sa->sin_len = sizeof(*sa);
#endif
	sa->sin_family = AF_INET;
	sa->sin_addr.s_addr = ip_net;
	sa->sin_port = port_net;
}

static void record_dead_vport(struct muxd_state *st, uint16_t vport)
{
	if (!vport)
		return;
	st->dead_vports[st->dead_vport_pos] = (struct muxd_dead_vport){
		.vport = vport,
		.died_ms = rdfi_mux_now_ms(),
	};
	st->dead_vport_pos = (st->dead_vport_pos + 1u) % MUXD_DEAD_VPORTS_MAX;
}

static bool is_recently_dead_vport(struct muxd_state *st, uint16_t vport, uint64_t now)
{
	for (uint32_t i = 0; i < MUXD_DEAD_VPORTS_MAX; i++) {
		if (st->dead_vports[i].vport == vport &&
		    now - st->dead_vports[i].died_ms < 30000u)
			return true;
	}
	return false;
}

static struct muxd_client *find_client_by_vport(struct muxd_state *st, uint16_t vport)
{
	if (!vport)
		return NULL;
	for (uint32_t i = 0; i < RDFI_MUX_MAX_CLIENTS; i++) {
		if (st->clients[i].used && !st->clients[i].domain_only &&
		    st->clients[i].vport == vport)
			return &st->clients[i];
	}
	return NULL;
}

static uint16_t alloc_vport(struct muxd_state *st, uint16_t req_vport_net)
{
	if (req_vport_net != 0) {
		if (find_client_by_vport(st, req_vport_net))
			return 0;	/* already taken */
		/* Clear from dead_vports if reused by a fresh run. */
		for (uint32_t i = 0; i < MUXD_DEAD_VPORTS_MAX; i++) {
			if (st->dead_vports[i].vport == req_vport_net)
				st->dead_vports[i].vport = 0;
		}
		return req_vport_net;
	}

	uint32_t span = RDFI_MUX_VPORT_MAX - RDFI_MUX_VPORT_MIN + 1u;

	for (uint32_t tries = 0; tries < span; tries++) {
		uint16_t host_p = st->next_vport_host++;

		if (st->next_vport_host > RDFI_MUX_VPORT_MAX)
			st->next_vport_host = RDFI_MUX_VPORT_MIN;
		uint16_t net_p = htons(host_p);

		if (net_p == st->mux_port)
			continue;
		if (!find_client_by_vport(st, net_p)) {
			for (uint32_t i = 0; i < MUXD_DEAD_VPORTS_MAX; i++) {
				if (st->dead_vports[i].vport == net_p)
					st->dead_vports[i].vport = 0;
			}
			return net_p;
		}
	}
	return 0;
}

/* ---- per-client non-blocking RX delivery & overflow FIFO ----------------- */

static void send_peer_err(struct muxd_state *st, uint32_t target_ip, uint16_t target_vport,
			  uint32_t failed_ip, uint16_t failed_vport, int err);

static bool flush_client_overflow(struct muxd_client *c)
{
	bool moved = false;

	if (!c->used || c->domain_only || !c->shm || c->corrupted)
		return false;
	while (c->ovf_head) {
		struct muxd_ovf_node *n = c->ovf_head;
		int rc = rdfi_mux_ring_try_push(c->shm->d2c_buf, RDFI_MUX_RING_SIZE,
						&c->d2c_head_priv, &c->shm->ctrl.d2c_head,
						&c->shm->ctrl.d2c_tail,
						&n->hdr, n->payload, n->hdr.payload_len);

		if (rc == -EPROTO) {
			c->corrupted = true;
			break;
		}
		if (rc != 0)
			break;
		c->ovf_head = n->next;
		if (!c->ovf_head)
			c->ovf_tail = NULL;
		c->ovf_bytes -= sizeof(*n) + n->hdr.payload_len;
		free(n);
		moved = true;
	}
	return moved;
}

static void client_free_overflow(struct muxd_client *c)
{
	while (c->ovf_head) {
		struct muxd_ovf_node *n = c->ovf_head;

		c->ovf_head = n->next;
		free(n);
	}
	c->ovf_tail = NULL;
	c->ovf_bytes = 0;
}

static void deliver_to_client(struct muxd_state *st, struct muxd_client *c,
			      const struct rdfi_mux_hdr *hdr,
			      const uint8_t *payload, uint32_t plen)
{
	if (!c || !c->used || c->domain_only || !c->shm)
		return;
	if (c->overflowed || c->corrupted) {
		if (hdr->type != RDFI_MUX_REC_PEER_ERR) {
			send_peer_err(st, hdr->src_ip, hdr->src_vport,
				      hdr->dst_ip, hdr->dst_vport,
				      c->overflowed ? ENOBUFS : ECONNRESET);
		}
		return;
	}

	if (c->ovf_head)
		(void)flush_client_overflow(c);
	if (c->corrupted) {
		if (hdr->type != RDFI_MUX_REC_PEER_ERR) {
			send_peer_err(st, hdr->src_ip, hdr->src_vport,
				      hdr->dst_ip, hdr->dst_vport, ECONNRESET);
		}
		return;
	}

	if (!c->ovf_head) {
		int rc = rdfi_mux_ring_try_push(c->shm->d2c_buf, RDFI_MUX_RING_SIZE,
						&c->d2c_head_priv, &c->shm->ctrl.d2c_head,
						&c->shm->ctrl.d2c_tail,
						hdr, payload, plen);

		if (rc == 0)
			return;
		if (rc == -EPROTO) {
			c->corrupted = true;
			if (hdr->type != RDFI_MUX_REC_PEER_ERR) {
				send_peer_err(st, hdr->src_ip, hdr->src_vport,
					      hdr->dst_ip, hdr->dst_vport, ECONNRESET);
			}
			return;
		}
	}

	/* Client RX ring is full (e.g., SIGSTOPped rank): spill into private FIFO, NEVER block! */
	size_t need = sizeof(struct muxd_ovf_node) + plen;

	if (c->ovf_bytes + need > RDFI_MUX_OVERFLOW_MAX_BYTES) {
		fprintf(stderr, "rdmany-muxd: client vport %u exceeded %u MiB RX overflow cap; "
			"reaping stalled client\n", ntohs(c->vport),
			RDFI_MUX_OVERFLOW_MAX_BYTES >> 20);
		c->overflowed = true;
		if (hdr->type != RDFI_MUX_REC_PEER_ERR) {
			send_peer_err(st, hdr->src_ip, hdr->src_vport,
				      hdr->dst_ip, hdr->dst_vport, ENOBUFS);
		}
		return;
	}

	struct muxd_ovf_node *n = malloc(need);

	if (!n) {
		c->overflowed = true;
		if (hdr->type != RDFI_MUX_REC_PEER_ERR) {
			send_peer_err(st, hdr->src_ip, hdr->src_vport,
				      hdr->dst_ip, hdr->dst_vport, ENOBUFS);
		}
		return;
	}
	n->next = NULL;
	n->hdr = *hdr;
	if (plen && payload)
		memcpy(n->payload, payload, plen);
	if (c->ovf_tail)
		c->ovf_tail->next = n;
	else
		c->ovf_head = n;
	c->ovf_tail = n;
	c->ovf_bytes += need;
}

/* ---- remote RDMA send & peer AV table ------------------------------------ */

static void route_record(struct muxd_state *st, const struct rdfi_mux_hdr *hdr,
			 const uint8_t *payload, uint32_t plen, bool from_cable);

static void send_peer_err(struct muxd_state *st, uint32_t target_ip, uint16_t target_vport,
			  uint32_t failed_ip, uint16_t failed_vport, int err)
{
	struct rdfi_mux_hdr h;

	memset(&h, 0, sizeof(h));
	h.magic = RDFI_MUX_REC_MAGIC;
	h.type = RDFI_MUX_REC_PEER_ERR;
	h.src_ip = failed_ip;
	h.src_vport = failed_vport;
	h.dst_ip = target_ip;
	h.dst_vport = target_vport;
	h.ack_id = rdfi_mux_errno_to_wire(err > 0 ? err : ECONNRESET);
	route_record(st, &h, NULL, 0, false);
}

static bool has_peer(const struct muxd_state *st, uint32_t ip_net, uint16_t port_net)
{
	for (uint32_t i = 0; i < st->npeers; i++) {
		if (st->peers[i].ip == ip_net && st->peers[i].port == port_net)
			return true;
	}
	return false;
}

static fi_addr_t get_or_insert_peer(struct muxd_state *st, uint32_t ip_net, uint16_t port_net)
{
	for (uint32_t i = 0; i < st->npeers; i++) {
		if (st->peers[i].ip == ip_net && st->peers[i].port == port_net)
			return st->peers[i].fi_addr;
	}
	if (st->npeers >= MUXD_MAX_PEERS)
		return FI_ADDR_UNSPEC;

	struct sockaddr_in sa;
	fi_addr_t fa = FI_ADDR_UNSPEC;

	make_sa(&sa, ip_net, port_net);
	int rc = fi_av_insert(st->av, &sa, 1, &fa, 0, NULL);

	if (rc != 1 || fa == FI_ADDR_UNSPEC)
		return FI_ADDR_UNSPEC;
	st->peers[st->npeers++] = (struct muxd_peer){
		.ip = ip_net,
		.port = port_net,
		.fi_addr = fa,
	};
	return fa;
}

static struct muxd_tx_slot *alloc_tx_slot(struct muxd_state *st)
{
	for (uint32_t i = 0; i < MUXD_TX_SLOTS; i++) {
		if (!st->tx_slots[i].busy) {
			st->tx_slots[i].busy = true;
			return &st->tx_slots[i];
		}
	}
	return NULL;
}

static int try_post_remote(struct muxd_state *st, uint32_t target_ip, uint16_t target_port,
			   const struct rdfi_mux_hdr *hdr, const uint8_t *payload, uint32_t plen)
{
	struct muxd_tx_slot *slot = alloc_tx_slot(st);
	fi_addr_t fa;
	ssize_t rc;

	if (!slot)
		return -FI_EAGAIN;
	fa = get_or_insert_peer(st, target_ip, target_port);
	if (fa == FI_ADDR_UNSPEC) {
		slot->busy = false;
		return -FI_EHOSTUNREACH;
	}
	memcpy(slot->buf, hdr, sizeof(*hdr));
	if (plen && payload)
		memcpy(slot->buf + sizeof(*hdr), payload, plen);
	slot->hdr = *hdr;

	rc = fi_send(st->ep, slot->buf, sizeof(*hdr) + plen, NULL, fa, slot);
	if (rc != 0) {
		slot->busy = false;
		return (int)rc;
	}
	st->tx_in_flight++;
	return 0;
}

static void drain_remote_txq(struct muxd_state *st)
{
	while (st->rtx_head) {
		struct muxd_rtx_node *n = st->rtx_head;
		int rc = try_post_remote(st, n->target_ip, n->target_port,
					 &n->hdr, n->payload, n->hdr.payload_len);

		if (rc == -FI_EAGAIN)
			break;
		st->rtx_head = n->next;
		if (!st->rtx_head)
			st->rtx_tail = NULL;
		if (st->rtx_count > 0)
			st->rtx_count--;
		size_t nsz = sizeof(*n) + n->hdr.payload_len;

		st->rtx_bytes = st->rtx_bytes >= nsz ? st->rtx_bytes - nsz : 0;
		if (rc != 0 && n->hdr.type != RDFI_MUX_REC_PEER_ERR) {
			send_peer_err(st, n->hdr.src_ip, n->hdr.src_vport,
				      n->hdr.dst_ip, n->hdr.dst_vport, -rc);
		}
		free(n);
	}
}

static void send_remote(struct muxd_state *st, uint32_t target_ip, uint16_t target_port,
			const struct rdfi_mux_hdr *hdr, const uint8_t *payload, uint32_t plen)
{
	if (!st->rtx_head) {
		int rc = try_post_remote(st, target_ip, target_port, hdr, payload, plen);

		if (rc == 0)
			return;
		if (rc != -FI_EAGAIN) {
			if (hdr->type != RDFI_MUX_REC_PEER_ERR)
				send_peer_err(st, hdr->src_ip, hdr->src_vport,
					      hdr->dst_ip, hdr->dst_vport, -rc);
			return;
		}
	}

	size_t need = sizeof(struct muxd_rtx_node) + plen;
	struct muxd_rtx_node *n = malloc(need);

	if (!n) {
		if (hdr->type != RDFI_MUX_REC_PEER_ERR) {
			send_peer_err(st, hdr->src_ip, hdr->src_vport,
				      hdr->dst_ip, hdr->dst_vport, ENOMEM);
		}
		return;
	}
	n->next = NULL;
	n->target_ip = target_ip;
	n->target_port = target_port;
	n->hdr = *hdr;
	if (plen && payload)
		memcpy(n->payload, payload, plen);
	if (st->rtx_tail)
		st->rtx_tail->next = n;
	else
		st->rtx_head = n;
	st->rtx_tail = n;
	st->rtx_count++;
	st->rtx_bytes += need;
}

/* ---- core router (intra-host SHM fast path vs inter-host RDMA cable) ----- */

static void route_record(struct muxd_state *st, const struct rdfi_mux_hdr *hdr,
			 const uint8_t *payload, uint32_t plen, bool from_cable)
{
	uint64_t now = rdfi_mux_now_ms();

	/* Remote broadcast PEER_ERR (dst_vport == 0): fan out to all active local ranks. */
	if (from_cable && hdr->type == RDFI_MUX_REC_PEER_ERR && hdr->dst_vport == 0) {
		for (uint32_t i = 0; i < RDFI_MUX_MAX_CLIENTS; i++) {
			struct muxd_client *dst = &st->clients[i];

			if (dst->used && !dst->domain_only) {
				struct rdfi_mux_hdr h = *hdr;

				h.dst_ip = st->host_ip;
				h.dst_vport = dst->vport;
				deliver_to_client(st, dst, &h, NULL, 0);
			}
		}
		return;
	}

	if (hdr->dst_ip == st->host_ip) {
		struct muxd_client *dst = find_client_by_vport(st, hdr->dst_vport);

		if (dst) {
			deliver_to_client(st, dst, hdr, payload, plen);
			return;
		}
		if (!from_cable && st->have_forced_peer) {
			send_remote(st, st->forced_peer_ip, st->forced_peer_port, hdr, payload, plen);
			return;
		}
		if (hdr->type != RDFI_MUX_REC_PEER_ERR) {
			int err = is_recently_dead_vport(st, hdr->dst_vport, now) ?
				  ECONNRESET : ECONNREFUSED;

			send_peer_err(st, hdr->src_ip, hdr->src_vport,
				      hdr->dst_ip, hdr->dst_vport, err);
		}
		return;
	}

	if (from_cable) {
		/* Arrived from remote host: deliver only to local client matching dst_vport. */
		struct muxd_client *dst = find_client_by_vport(st, hdr->dst_vport);

		if (dst) {
			deliver_to_client(st, dst, hdr, payload, plen);
		} else if (hdr->type != RDFI_MUX_REC_PEER_ERR) {
			send_peer_err(st, hdr->src_ip, hdr->src_vport,
				      hdr->dst_ip, hdr->dst_vport, ECONNRESET);
		}
		return;
	}

	/* Inter-host send over the single shared real rdmany RDMA endpoint. */
	if (st->have_forced_peer)
		send_remote(st, st->forced_peer_ip, st->forced_peer_port, hdr, payload, plen);
	else
		send_remote(st, hdr->dst_ip, st->mux_port, hdr, payload, plen);
}

/* ---- client accept, SHM creation, and reap on disconnect/SIGKILL --------- */

static void reap_client(struct muxd_state *st, struct muxd_client *c)
{
	if (!c->used)
		return;

	uint16_t dead_vport = c->vport;
	bool was_ep = !c->domain_only;
	bool corrupted = c->corrupted;
	bool unclean = was_ep && c->shm &&
		       !__atomic_load_n(&c->shm->ctrl.client_closed, __ATOMIC_ACQUIRE);

	/* Drain any last records written before a clean close. */
	if (was_ep && c->shm && !unclean && !corrupted) {
		for (int guard = 0; guard < 1024; guard++) {
			struct rdfi_mux_hdr h;
			const uint8_t *payload = NULL;
			uint32_t slen = 0;
			int rc = rdfi_mux_ring_peek(c->shm->c2d_buf, RDFI_MUX_RING_SIZE,
						    &c->shm->ctrl.c2d_head,
						    &c->c2d_tail_priv, &c->shm->ctrl.c2d_tail,
						    &h, &payload, &slen);

			if (rc <= 0)
				break;
			if (h.type == RDFI_MUX_REC_PEER_REG) {
				if (!st->have_forced_peer && h.dst_ip != 0 &&
				    h.dst_ip != st->host_ip)
					(void)get_or_insert_peer(st, h.dst_ip, st->mux_port);
				rdfi_mux_ring_consume(&c->c2d_tail_priv, &c->shm->ctrl.c2d_tail,
						      slen);
				continue;
			}
			if (h.type != RDFI_MUX_REC_EAGER && h.type != RDFI_MUX_REC_FIRST &&
			    h.type != RDFI_MUX_REC_NEXT && h.type != RDFI_MUX_REC_ACK)
				break;
			h.src_ip = st->host_ip;
			h.src_vport = c->vport;
			route_record(st, &h, payload, h.payload_len, false);
			rdfi_mux_ring_consume(&c->c2d_tail_priv, &c->shm->ctrl.c2d_tail, slen);
		}
	}

	client_free_overflow(c);
	if (c->shm) {
		__atomic_store_n(&c->shm->ctrl.daemon_dead, 1u, __ATOMIC_RELEASE);
		munmap(c->shm, c->shm_size);
		c->shm = NULL;
	}
	if (c->fd >= 0) {
		close(c->fd);
		c->fd = -1;
	}
	c->used = false;
	c->domain_only = false;
	c->overflowed = false;
	c->corrupted = false;
	c->vport = 0;
	c->d2c_head_priv = 0;
	c->c2d_tail_priv = 0;
	if (st->nclients > 0)
		st->nclients--;
	if (st->nclients == 0)
		st->idle_since_ms = rdfi_mux_now_ms();

	/*
	 * Notify every active local rank and every known remote peer that this
	 * virtual endpoint is gone, waking any peer waiting on an ACK, unfinished
	 * multi-chunk stream, or directed receive from dead_vport.
	 */
	if (was_ep && dead_vport != 0) {
		struct rdfi_mux_hdr pe;

		memset(&pe, 0, sizeof(pe));
		pe.magic = RDFI_MUX_REC_MAGIC;
		pe.type = RDFI_MUX_REC_PEER_ERR;
		pe.src_ip = st->host_ip;
		pe.src_vport = dead_vport;
		pe.ack_id = RDFI_MUX_ERR_CONNRESET;

		for (uint32_t i = 0; i < RDFI_MUX_MAX_CLIENTS; i++) {
			struct muxd_client *other = &st->clients[i];

			if (other->used && !other->domain_only &&
			    !other->overflowed && !other->corrupted) {
				pe.dst_ip = st->host_ip;
				pe.dst_vport = other->vport;
				deliver_to_client(st, other, &pe, NULL, 0);
			}
		}
		for (uint32_t p = 0; p < st->npeers; p++) {
			pe.dst_ip = st->peers[p].ip;
			pe.dst_vport = 0;	/* remote broadcast sentinel */
			send_remote(st, st->peers[p].ip, st->peers[p].port, &pe, NULL, 0);
		}
		record_dead_vport(st, dead_vport);
	}
}

static void fill_random_bytes(uint8_t *buf, size_t len)
{
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
	arc4random_buf(buf, len);
#else
	size_t got = 0;

#ifdef __linux__
	while (got < len) {
		ssize_t n = getrandom(buf + got, len - got, 0);

		if (n > 0) {
			got += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		break;
	}
#endif
	if (got < len) {
		int fd = open("/dev/urandom", O_RDONLY);

		if (fd >= 0) {
			while (got < len) {
				ssize_t n = read(fd, buf + got, len - got);

				if (n > 0) {
					got += (size_t)n;
					continue;
				}
				if (n < 0 && errno == EINTR)
					continue;
				break;
			}
			close(fd);
		}
	}
	if (got < len) {
		uint64_t x = rdfi_mux_now_ms() ^ ((uint64_t)getpid() << 32) ^ (uintptr_t)buf;

		while (got < len) {
			x ^= x << 13;
			x ^= x >> 7;
			x ^= x << 17;
			buf[got++] = (uint8_t)(x & 0xffu);
		}
	}
#endif
}

static int create_unlinked_shm(struct rdfi_mux_shm **map_out)
{
	char name[32];
	int fd = -1;
	size_t sz = sizeof(struct rdfi_mux_shm);
	struct rdfi_mux_shm *m;

	for (int attempt = 0; attempt < 32; attempt++) {
		uint64_t rnd = 0;

		fill_random_bytes((uint8_t *)&rnd, 6);
		/* 17 bytes total (<= macOS PSHMNAMLEN 31), 48 bits cryptographic entropy. */
		snprintf(name, sizeof(name), "/rmx-%012llx",
			 (unsigned long long)(rnd & 0xffffffffffffULL));
		fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
		if (fd >= 0) {
			/* Unlink immediately: 0 leftover /dev/shm files even on SIGKILL! */
			(void)shm_unlink(name);
			break;
		}
		if (errno != EEXIST)
			return -errno;
	}
	if (fd < 0)
		return -EEXIST;
	rdfi_mux_set_cloexec(fd);

	if (ftruncate(fd, (off_t)sz) != 0) {
		int err = errno;

		close(fd);
		return -err;
	}
	m = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) {
		int err = errno;

		close(fd);
		return -err;
	}
	memset(&m->ctrl, 0, sizeof(m->ctrl));
	m->ctrl.magic = RDFI_MUX_CTRL_MAGIC;
	m->ctrl.version = RDFI_MUX_VERSION;
	m->ctrl.ring_size = RDFI_MUX_RING_SIZE;
	*map_out = m;
	return fd;
}

static void drop_pending(struct muxd_state *st, struct muxd_pending *p)
{
	if (!p->used)
		return;
	if (p->fd >= 0)
		close(p->fd);
	p->fd = -1;
	p->used = false;
	p->have = 0;
	if (st->npending > 0)
		st->npending--;
}

static void finish_pending_hello(struct muxd_state *st, struct muxd_pending *p)
{
	int cfd = p->fd;
	struct rdfi_mux_hello hello;
	struct rdfi_mux_reply rep;

	memcpy(&hello, p->buf, sizeof(hello));
	p->fd = -1;
	p->used = false;
	p->have = 0;
	if (st->npending > 0)
		st->npending--;

	memset(&rep, 0, sizeof(rep));
	rep.magic = RDFI_MUX_CTRL_MAGIC;
	rep.version = RDFI_MUX_VERSION;
	rep.host_ip = st->host_ip;
	rep.mux_port = st->mux_port;
	rep.ring_size = RDFI_MUX_RING_SIZE;

	if (hello.magic != RDFI_MUX_CTRL_MAGIC || hello.version != RDFI_MUX_VERSION) {
		close(cfd);
		return;
	}

	int slot = -1;

	for (uint32_t i = 0; i < RDFI_MUX_MAX_CLIENTS; i++) {
		if (!st->clients[i].used) {
			slot = (int)i;
			break;
		}
	}
	if (slot < 0) {
		rep.status = ENOMEM;
		(void)send(cfd, &rep, sizeof(rep), RDFI_MUX_MSG_NOSIGNAL | MSG_DONTWAIT);
		close(cfd);
		return;
	}

	struct muxd_client *c = &st->clients[slot];

	memset(c, 0, sizeof(*c));
	c->fd = cfd;
	c->pid = hello.pid;

	if (hello.kind == RDFI_MUX_HELLO_DOMAIN) {
		rep.status = 0;
		rep.client_id = (uint32_t)slot;
		if (send(cfd, &rep, sizeof(rep), RDFI_MUX_MSG_NOSIGNAL | MSG_DONTWAIT) !=
		    (ssize_t)sizeof(rep)) {
			close(cfd);
			c->fd = -1;
			return;
		}
		c->used = true;
		c->domain_only = true;
		st->nclients++;
		st->idle_since_ms = 0;
		st->last_active_ms = rdfi_mux_now_ms();
		return;
	}

	if (hello.kind == RDFI_MUX_HELLO_EP) {
		uint16_t vport = alloc_vport(st, hello.req_vport);

		if (!vport) {
			rep.status = EADDRINUSE;
			(void)rdfi_mux_send_with_fd(cfd, &rep, sizeof(rep), -1);
			close(cfd);
			c->fd = -1;
			return;
		}

		struct rdfi_mux_shm *shm = NULL;
		int shm_fd = create_unlinked_shm(&shm);

		if (shm_fd < 0) {
			rep.status = -shm_fd;
			(void)rdfi_mux_send_with_fd(cfd, &rep, sizeof(rep), -1);
			close(cfd);
			c->fd = -1;
			return;
		}

		rep.status = 0;
		rep.assigned_vport = vport;
		rep.client_id = (uint32_t)slot;
		if (rdfi_mux_send_with_fd(cfd, &rep, sizeof(rep), shm_fd) != 0) {
			close(shm_fd);
			munmap(shm, sizeof(*shm));
			close(cfd);
			c->fd = -1;
			return;
		}
		close(shm_fd);

		c->used = true;
		c->domain_only = false;
		c->vport = vport;
		c->shm = shm;
		c->shm_size = sizeof(*shm);
		c->d2c_head_priv = 0;
		c->c2d_tail_priv = 0;
		st->nclients++;
		st->idle_since_ms = 0;
		st->last_active_ms = rdfi_mux_now_ms();
		return;
	}

	rep.status = EINVAL;
	(void)send(cfd, &rep, sizeof(rep), RDFI_MUX_MSG_NOSIGNAL | MSG_DONTWAIT);
	close(cfd);
	c->fd = -1;
}

static void progress_pending(struct muxd_state *st, struct muxd_pending *p)
{
	while (p->used && p->have < sizeof(p->buf)) {
		ssize_t n = recv(p->fd, p->buf + p->have, sizeof(p->buf) - p->have, MSG_DONTWAIT);

		if (n > 0) {
			p->have += (size_t)n;
			continue;
		}
		if (n == 0) {
			drop_pending(st, p);
			return;
		}
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			return;
		drop_pending(st, p);
		return;
	}
	if (p->used && p->have == sizeof(p->buf))
		finish_pending_hello(st, p);
}

static void accept_clients(struct muxd_state *st)
{
	for (;;) {
		int cfd = accept(st->listen_fd, NULL, NULL);

		if (cfd < 0)
			break;
		rdfi_mux_set_cloexec(cfd);
		rdfi_mux_set_nonblock(cfd);
		rdfi_mux_set_nosigpipe(cfd);

		if (rdfi_mux_check_peer_uid(cfd) != 0) {
			close(cfd);
			continue;
		}

		int pslot = -1;

		for (uint32_t i = 0; i < MUXD_MAX_PENDING; i++) {
			if (!st->pending[i].used) {
				pslot = (int)i;
				break;
			}
		}
		if (pslot < 0) {
			close(cfd);
			continue;
		}

		struct muxd_pending *p = &st->pending[pslot];

		p->used = true;
		p->fd = cfd;
		p->born_ms = rdfi_mux_now_ms();
		p->have = 0;
		st->npending++;
		progress_pending(st, p);
	}
}

/* ---- RDMA CQ polling ----------------------------------------------------- */

static struct muxd_peer *find_peer_by_ip(struct muxd_state *st, uint32_t ip_net)
{
	for (uint32_t i = 0; i < st->npeers; i++) {
		if (st->peers[i].ip == ip_net)
			return &st->peers[i];
	}
	return NULL;
}

static bool verify_cable_sender(struct muxd_state *st, fi_addr_t src_addr,
				const struct rdfi_mux_hdr *h)
{
	if (h->type != RDFI_MUX_REC_EAGER && h->type != RDFI_MUX_REC_FIRST &&
	    h->type != RDFI_MUX_REC_NEXT && h->type != RDFI_MUX_REC_ACK &&
	    h->type != RDFI_MUX_REC_PEER_ERR)
		return false;

	if (src_addr != FI_ADDR_NOTAVAIL) {
		struct sockaddr_in src_sa;
		size_t salen = sizeof(src_sa);

		memset(&src_sa, 0, sizeof(src_sa));
		if (fi_av_lookup(st->av, src_addr, &src_sa, &salen) != 0 ||
		    salen < sizeof(src_sa))
			return false;
		if (st->have_forced_peer) {
			if (src_sa.sin_addr.s_addr != st->forced_peer_ip ||
			    src_sa.sin_port != st->forced_peer_port ||
			    h->src_ip != st->forced_peer_ip)
				return false;
			/* Even in single-IP sim mode, never let remote spoof a local vport. */
			if (find_client_by_vport(st, h->src_vport) != NULL)
				return false;
			return true;
		}
		if (src_sa.sin_addr.s_addr == st->host_ip)
			return false;
		struct muxd_peer *p = find_peer_by_ip(st, src_sa.sin_addr.s_addr);

		if (p)
			p->av_seen = true;
		return src_sa.sin_addr.s_addr == h->src_ip;
	}

	/*
	 * src_addr == FI_ADDR_NOTAVAIL can happen legitimately for the initial
	 * CQ entries queued before a newly-connected cable-authenticated peer was
	 * inserted into st->av (including all entries in the same CQ batch).
	 * Query the authenticated active connections directly from rdmany and admit
	 * h->src_ip only if it matches an active cable-authenticated peer whose
	 * post-AV CQ entries have not yet been observed (av_seen == false).
	 */
	if (st->have_forced_peer || h->src_ip == 0 || h->src_ip == st->host_ip)
		return false;

	struct sockaddr_in conn_sas[MUXD_MAX_PEERS];
	size_t clen = sizeof(conn_sas);

	if (fi_getopt(&st->ep->fid, FI_OPT_ENDPOINT, RDFI_OPT_CONNECTED_PEERS,
		      conn_sas, &clen) != 0)
		return false;

	size_t n = clen / sizeof(conn_sas[0]);
	bool matched_new = false;

	for (size_t i = 0; i < n; i++) {
		uint32_t pip = conn_sas[i].sin_addr.s_addr;
		uint16_t pport = conn_sas[i].sin_port;

		if (pip == 0 || pip == st->host_ip)
			continue;
		if (!has_peer(st, pip, pport))
			(void)get_or_insert_peer(st, pip, pport);
		if (pip == h->src_ip) {
			struct muxd_peer *p = find_peer_by_ip(st, pip);

			if (p && !p->av_seen)
				matched_new = true;
		}
	}
	return matched_new;
}

static bool poll_rdma_rx(struct muxd_state *st)
{
	struct fi_cq_data_entry entries[16];
	fi_addr_t src_addrs[16];
	ssize_t n;
	bool active = false;

	for (;;) {
		n = fi_cq_readfrom(st->rx_cq, entries, 16, src_addrs);
		if (n == -FI_EAGAIN || n == 0)
			break;
		if (n == -FI_EAVAIL) {
			struct fi_cq_err_entry err;

			memset(&err, 0, sizeof(err));
			if (fi_cq_readerr(st->rx_cq, &err, 0) > 0 && err.op_context) {
				struct muxd_rx_slot *slot = err.op_context;

				(void)fi_recv(st->ep, slot->buf, MUXD_BUF_SIZE, NULL,
					      FI_ADDR_UNSPEC, slot);
			}
			continue;
		}
		if (n < 0)
			break;

		active = true;
		for (ssize_t i = 0; i < n; i++) {
			struct muxd_rx_slot *slot = entries[i].op_context;
			size_t len = entries[i].len;

			if (!slot)
				continue;
			if (len >= sizeof(struct rdfi_mux_hdr)) {
				struct rdfi_mux_hdr h;

				memcpy(&h, slot->buf, sizeof(h));
				if (h.magic == RDFI_MUX_REC_MAGIC &&
				    h.payload_len <= RDFI_MUX_CHUNK_MAX &&
				    sizeof(h) + h.payload_len <= len &&
				    verify_cable_sender(st, src_addrs[i], &h)) {
					route_record(st, &h, slot->buf + sizeof(h),
						     h.payload_len, true);
				}
			}
			/* Immediately re-post RX buffer regardless of slow/SIGSTOPped local rank! */
			(void)fi_recv(st->ep, slot->buf, MUXD_BUF_SIZE, NULL,
				      FI_ADDR_UNSPEC, slot);
		}
	}
	for (uint32_t i = 0; i < RDFI_MUX_MAX_CLIENTS; i++) {
		if (st->clients[i].used &&
		    (st->clients[i].overflowed || st->clients[i].corrupted)) {
			reap_client(st, &st->clients[i]);
			active = true;
		}
	}
	return active;
}

static bool poll_rdma_tx(struct muxd_state *st)
{
	struct fi_cq_entry entries[16];
	ssize_t n;
	bool active = false;

	for (;;) {
		n = fi_cq_read(st->tx_cq, entries, 16);
		if (n == -FI_EAGAIN || n == 0)
			break;
		if (n == -FI_EAVAIL) {
			struct fi_cq_err_entry err;

			memset(&err, 0, sizeof(err));
			if (fi_cq_readerr(st->tx_cq, &err, 0) > 0 && err.op_context) {
				struct muxd_tx_slot *slot = err.op_context;

				if (slot->hdr.type != RDFI_MUX_REC_PEER_ERR) {
					send_peer_err(st, slot->hdr.src_ip, slot->hdr.src_vport,
						      slot->hdr.dst_ip, slot->hdr.dst_vport,
						      err.err ? err.err : FI_EIO);
				}
				slot->busy = false;
				if (st->tx_in_flight > 0)
					st->tx_in_flight--;
			}
			active = true;
			continue;
		}
		if (n < 0)
			break;

		active = true;
		for (ssize_t i = 0; i < n; i++) {
			struct muxd_tx_slot *slot = entries[i].op_context;

			if (slot) {
				slot->busy = false;
				if (st->tx_in_flight > 0)
					st->tx_in_flight--;
			}
		}
	}
	if (st->rtx_head)
		drain_remote_txq(st);
	return active;
}

/* ---- drain clients' SHM TX rings (round-robin, fair batch) --------------- */

static bool drain_client_rings(struct muxd_state *st)
{
	bool active = false;

	for (uint32_t i = 0; i < RDFI_MUX_MAX_CLIENTS; i++) {
		struct muxd_client *c = &st->clients[i];

		if (!c->used || c->domain_only || !c->shm)
			continue;

		if (c->ovf_head && flush_client_overflow(c))
			active = true;

		if (c->overflowed || c->corrupted) {
			reap_client(st, c);
			active = true;
			continue;
		}

		for (int batch = 0; batch < 8; batch++) {
			struct rdfi_mux_hdr h;
			const uint8_t *payload = NULL;
			uint32_t slen = 0;
			int rc = rdfi_mux_ring_peek(c->shm->c2d_buf, RDFI_MUX_RING_SIZE,
						    &c->shm->ctrl.c2d_head,
						    &c->c2d_tail_priv, &c->shm->ctrl.c2d_tail,
						    &h, &payload, &slen);

			if (rc == 0)
				break;
			if (rc < 0) {
				fprintf(stderr, "rdmany-muxd: malformed TX record from client vport %u; "
					"disconnecting\n", ntohs(c->vport));
				c->corrupted = true;
				reap_client(st, c);
				active = true;
				break;
			}

			if (h.type == RDFI_MUX_REC_PEER_REG) {
				if (!st->have_forced_peer && h.dst_ip != 0 &&
				    h.dst_ip != st->host_ip)
					(void)get_or_insert_peer(st, h.dst_ip, st->mux_port);
				rdfi_mux_ring_consume(&c->c2d_tail_priv, &c->shm->ctrl.c2d_tail,
						      slen);
				active = true;
				continue;
			}

			if (h.type != RDFI_MUX_REC_EAGER && h.type != RDFI_MUX_REC_FIRST &&
			    h.type != RDFI_MUX_REC_NEXT && h.type != RDFI_MUX_REC_ACK) {
				fprintf(stderr, "rdmany-muxd: invalid TX record type %u from client "
					"vport %u; disconnecting\n", h.type, ntohs(c->vport));
				c->corrupted = true;
				reap_client(st, c);
				active = true;
				break;
			}

			/*
			 * Apply cable back-pressure: when the bounded remote TX queue is
			 * full, leave remote-bound records in the client's SHM ring so
			 * back-pressure propagates naturally to the sending rank.
			 */
			bool cable_full = st->rtx_count >= MUXD_RTX_MAX_NODES ||
					  st->rtx_bytes >= MUXD_RTX_MAX_BYTES;

			if (cable_full) {
				bool is_remote = st->have_forced_peer ?
					(find_client_by_vport(st, h.dst_vport) == NULL) :
					(h.dst_ip != st->host_ip);

				if (is_remote)
					break;
			}

			/* Stamp authoritative source address from client's registered vport. */
			h.src_ip = st->host_ip;
			h.src_vport = c->vport;
			route_record(st, &h, payload, h.payload_len, false);
			rdfi_mux_ring_consume(&c->c2d_tail_priv, &c->shm->ctrl.c2d_tail, slen);
			active = true;
			if (!c->used || c->overflowed || c->corrupted) {
				if (c->used)
					reap_client(st, c);
				break;
			}
		}
	}
	return active;
}

static bool has_any_client_tx(struct muxd_state *st)
{
	for (uint32_t i = 0; i < RDFI_MUX_MAX_CLIENTS; i++) {
		struct muxd_client *c = &st->clients[i];

		if (!c->used || c->domain_only || !c->shm)
			continue;
		if (__atomic_load_n(&c->shm->ctrl.c2d_head, __ATOMIC_SEQ_CST) != c->c2d_tail_priv)
			return true;
	}
	return false;
}

static void set_all_sleeping(struct muxd_state *st, uint32_t val)
{
	for (uint32_t i = 0; i < RDFI_MUX_MAX_CLIENTS; i++) {
		struct muxd_client *c = &st->clients[i];

		if (c->used && !c->domain_only && c->shm)
			__atomic_store_n(&c->shm->ctrl.daemon_sleeping, val, __ATOMIC_SEQ_CST);
	}
	if (val)
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static void poll_sockets(struct muxd_state *st, int timeout_ms)
{
	struct pollfd pfds[RDFI_MUX_MAX_CLIENTS + MUXD_MAX_PENDING + 1];
	int kind_map[RDFI_MUX_MAX_CLIENTS + MUXD_MAX_PENDING + 1];
	int slot_map[RDFI_MUX_MAX_CLIENTS + MUXD_MAX_PENDING + 1];
	nfds_t nfds = 0;
	uint64_t now = rdfi_mux_now_ms();

	/* Expire stalled handshakes without blocking active ranks. */
	if (st->npending > 0) {
		for (uint32_t i = 0; i < MUXD_MAX_PENDING; i++) {
			if (st->pending[i].used &&
			    now - st->pending[i].born_ms >= MUXD_HANDSHAKE_MS)
				drop_pending(st, &st->pending[i]);
		}
	}

	pfds[nfds] = (struct pollfd){ .fd = st->listen_fd, .events = POLLIN };
	kind_map[nfds] = 0;
	slot_map[nfds++] = -1;

	for (uint32_t i = 0; i < MUXD_MAX_PENDING; i++) {
		if (!st->pending[i].used || st->pending[i].fd < 0)
			continue;
		pfds[nfds] = (struct pollfd){ .fd = st->pending[i].fd, .events = POLLIN };
		kind_map[nfds] = 1;
		slot_map[nfds++] = (int)i;
	}

	for (uint32_t i = 0; i < RDFI_MUX_MAX_CLIENTS; i++) {
		if (!st->clients[i].used || st->clients[i].fd < 0)
			continue;
		pfds[nfds] = (struct pollfd){ .fd = st->clients[i].fd, .events = POLLIN };
		kind_map[nfds] = 2;
		slot_map[nfds++] = (int)i;
	}

	int pr = poll(pfds, nfds, timeout_ms);

	if (pr <= 0)
		return;

	if (pfds[0].revents & POLLIN)
		accept_clients(st);

	for (nfds_t k = 1; k < nfds; k++) {
		if (!pfds[k].revents)
			continue;
		if (kind_map[k] == 1) {
			struct muxd_pending *p = &st->pending[slot_map[k]];

			if (!p->used)
				continue;
			if (pfds[k].revents & (POLLHUP | POLLERR | POLLNVAL))
				drop_pending(st, p);
			else if (pfds[k].revents & POLLIN)
				progress_pending(st, p);
			continue;
		}

		struct muxd_client *c = &st->clients[slot_map[k]];

		if (!c->used)
			continue;
		if (pfds[k].revents & (POLLHUP | POLLERR | POLLNVAL)) {
			reap_client(st, c);
			continue;
		}
		if (pfds[k].revents & POLLIN) {
			uint8_t sink[64];
			ssize_t n = recv(c->fd, sink, sizeof(sink), MSG_DONTWAIT);

			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
				reap_client(st, c);
			} else {
				st->last_active_ms = rdfi_mux_now_ms();
			}
		}
	}
}

/* ---- RDMA initialization & teardown -------------------------------------- */

static int init_rdma(struct muxd_state *st, const char *domain_arg, uint16_t mux_port_host)
{
	struct fi_info hints, *info = NULL;
	struct fi_ep_attr ep_attr;
	struct fi_domain_attr dom_attr;
	struct fi_fabric_attr fab_attr;
	struct sockaddr_in src_sa, bound_sa;
	size_t bound_len = sizeof(bound_sa);
	struct fi_av_attr av_attr;
	struct fi_cq_attr cq_attr;
	int rc;

	memset(&hints, 0, sizeof(hints));
	memset(&ep_attr, 0, sizeof(ep_attr));
	memset(&dom_attr, 0, sizeof(dom_attr));
	memset(&fab_attr, 0, sizeof(fab_attr));

	hints.caps = FI_MSG | FI_SOURCE;
	hints.addr_format = FI_SOCKADDR_IN;
	ep_attr.type = FI_EP_RDM;
	fab_attr.prov_name = "rdmany";
	if (domain_arg && *domain_arg)
		dom_attr.name = (char *)domain_arg;

	make_sa(&src_sa, htonl(INADDR_ANY), htons(mux_port_host));
	const char *addr_env = getenv("FI_RDMANY_ADDR");

	if (addr_env && *addr_env)
		(void)inet_pton(AF_INET, addr_env, &src_sa.sin_addr);

	hints.ep_attr = &ep_attr;
	hints.domain_attr = &dom_attr;
	hints.fabric_attr = &fab_attr;
	hints.src_addr = &src_sa;
	hints.src_addrlen = sizeof(src_sa);

	rc = g_lf.getinfo(FI_VERSION(1, 20), NULL, NULL, 0, &hints, &info);
	if (rc != 0 || !info) {
		fprintf(stderr, "rdmany-muxd: fi_getinfo(rdmany) failed: %s\n",
			g_lf.strerror(-rc));
		return rc ? rc : -FI_ENODATA;
	}

	rc = g_lf.fabric(info->fabric_attr, &st->fabric, NULL);
	if (rc)
		goto err;
	rc = fi_domain(st->fabric, info, &st->domain, NULL);
	if (rc)
		goto err;

	memset(&av_attr, 0, sizeof(av_attr));
	av_attr.type = FI_AV_TABLE;
	av_attr.count = MUXD_MAX_PEERS;
	rc = fi_av_open(st->domain, &av_attr, &st->av, NULL);
	if (rc)
		goto err;

	memset(&cq_attr, 0, sizeof(cq_attr));
	cq_attr.size = 1024;
	cq_attr.format = FI_CQ_FORMAT_CONTEXT;
	rc = fi_cq_open(st->domain, &cq_attr, &st->tx_cq, NULL);
	if (rc)
		goto err;

	cq_attr.format = FI_CQ_FORMAT_DATA;
	rc = fi_cq_open(st->domain, &cq_attr, &st->rx_cq, NULL);
	if (rc)
		goto err;

	rc = fi_endpoint(st->domain, info, &st->ep, NULL);
	if (rc)
		goto err;
	rc = fi_ep_bind(st->ep, &st->av->fid, 0);
	if (rc)
		goto err;
	rc = fi_ep_bind(st->ep, &st->tx_cq->fid, FI_TRANSMIT);
	if (rc)
		goto err;
	rc = fi_ep_bind(st->ep, &st->rx_cq->fid, FI_RECV);
	if (rc)
		goto err;
	rc = fi_enable(st->ep);
	if (rc)
		goto err;

	memset(&bound_sa, 0, sizeof(bound_sa));
	rc = fi_getname(&st->ep->fid, &bound_sa, &bound_len);
	if (rc)
		goto err;
	st->host_ip = bound_sa.sin_addr.s_addr;
	st->mux_port = bound_sa.sin_port;

	/* Optional FI_RDMANY_MUX_PEER=<ip>:<port> for single-IP simulation tests. */
	const char *fpeer = getenv("FI_RDMANY_MUX_PEER");

	if (fpeer && *fpeer) {
		const char *colon = strchr(fpeer, ':');

		if (colon && (size_t)(colon - fpeer) < INET_ADDRSTRLEN) {
			char ip_s[INET_ADDRSTRLEN];
			struct in_addr in;
			long p = strtol(colon + 1, NULL, 10);

			memcpy(ip_s, fpeer, (size_t)(colon - fpeer));
			ip_s[colon - fpeer] = '\0';
			if (inet_pton(AF_INET, ip_s, &in) == 1 && p > 0 && p <= 65535) {
				st->have_forced_peer = true;
				st->forced_peer_ip = in.s_addr;
				st->forced_peer_port = htons((uint16_t)p);
				(void)get_or_insert_peer(st, st->forced_peer_ip,
							 st->forced_peer_port);
			}
		}
	}

	if (posix_memalign((void **)&st->rx_slab, 4096, (size_t)MUXD_RX_SLOTS * MUXD_BUF_SIZE) ||
	    posix_memalign((void **)&st->tx_slab, 4096, (size_t)MUXD_TX_SLOTS * MUXD_BUF_SIZE)) {
		rc = -FI_ENOMEM;
		goto err;
	}
	for (uint32_t i = 0; i < MUXD_TX_SLOTS; i++) {
		st->tx_slots[i].idx = i;
		st->tx_slots[i].busy = false;
		st->tx_slots[i].buf = st->tx_slab + (size_t)i * MUXD_BUF_SIZE;
	}
	for (uint32_t i = 0; i < MUXD_RX_SLOTS; i++) {
		st->rx_slots[i].idx = i;
		st->rx_slots[i].buf = st->rx_slab + (size_t)i * MUXD_BUF_SIZE;
		rc = (int)fi_recv(st->ep, st->rx_slots[i].buf, MUXD_BUF_SIZE, NULL,
				  FI_ADDR_UNSPEC, &st->rx_slots[i]);
		if (rc)
			goto err;
	}

	g_lf.freeinfo(info);
	return 0;

err:
	if (info)
		g_lf.freeinfo(info);
	return rc;
}

static int acquire_shutdown_lock(const char *lock_path)
{
	if (!lock_path || !lock_path[0])
		return -1;
	for (int tries = 0; tries < 8; tries++) {
		struct stat st_fd, st_path;
		int lfd = open(lock_path, O_RDWR | O_CREAT, 0600);

		if (lfd < 0)
			return -1;
		rdfi_mux_set_cloexec(lfd);
		while (flock(lfd, LOCK_EX) != 0) {
			if (errno != EINTR) {
				close(lfd);
				return -1;
			}
		}
		if (fstat(lfd, &st_fd) == 0 && lstat(lock_path, &st_path) == 0 &&
		    st_fd.st_ino == st_path.st_ino)
			return lfd;
		flock(lfd, LOCK_UN);
		close(lfd);
	}
	return -1;
}

static void cleanup_all(struct muxd_state *st, bool take_shutdown_lock)
{
	int lfd = -1;

	for (uint32_t i = 0; i < MUXD_MAX_PENDING; i++) {
		if (st->pending[i].used)
			drop_pending(st, &st->pending[i]);
	}
	for (uint32_t i = 0; i < RDFI_MUX_MAX_CLIENTS; i++) {
		if (st->clients[i].used)
			reap_client(st, &st->clients[i]);
	}
	while (st->rtx_head) {
		struct muxd_rtx_node *n = st->rtx_head;

		st->rtx_head = n->next;
		free(n);
	}
	st->rtx_tail = NULL;
	st->rtx_count = 0;
	st->rtx_bytes = 0;

	/*
	 * Hold LOCK_EX on lock_path across socket unlink AND fi_close(domain/fabric)
	 * so a new rank arriving at the end of grace_ms cannot spawn a second daemon
	 * before this daemon has finished releasing the RDMA cable.
	 */
	if (take_shutdown_lock && st->lock_path && st->lock_path[0])
		lfd = acquire_shutdown_lock(st->lock_path);

	if (st->listen_fd >= 0) {
		close(st->listen_fd);
		st->listen_fd = -1;
	}
	if (st->sock_path && st->sock_ino) {
		struct stat sb;

		if (lstat(st->sock_path, &sb) == 0 && sb.st_ino == st->sock_ino)
			(void)unlink(st->sock_path);
	}
	if (st->ep)
		(void)fi_close(&st->ep->fid);
	if (st->rx_cq)
		(void)fi_close(&st->rx_cq->fid);
	if (st->tx_cq)
		(void)fi_close(&st->tx_cq->fid);
	if (st->av)
		(void)fi_close(&st->av->fid);
	if (st->domain)
		(void)fi_close(&st->domain->fid);
	if (st->fabric)
		(void)fi_close(&st->fabric->fid);

	if (lfd >= 0) {
		struct stat st_fd, st_path;

		if (st->lock_path && fstat(lfd, &st_fd) == 0 &&
		    lstat(st->lock_path, &st_path) == 0 && st_fd.st_ino == st_path.st_ino)
			(void)unlink(st->lock_path);
		flock(lfd, LOCK_UN);
		close(lfd);
	}

	free(st->rx_slab);
	free(st->tx_slab);
	if (g_lf.handle)
		dlclose(g_lf.handle);
}

static void close_extra_fds(int keep_fd)
{
#ifdef __APPLE__
	const char *fddir = "/dev/fd";
#else
	const char *fddir = "/proc/self/fd";
#endif
	DIR *d = opendir(fddir);

	if (d) {
		int dfd = dirfd(d);
		struct dirent *ent;

		while ((ent = readdir(d)) != NULL) {
			char *end = NULL;
			long fd;

			if (ent->d_name[0] < '0' || ent->d_name[0] > '9')
				continue;
			fd = strtol(ent->d_name, &end, 10);
			if (!end || *end != '\0' || fd < 3 || fd > INT_MAX)
				continue;
			if ((int)fd == dfd || (int)fd == keep_fd)
				continue;
			close((int)fd);
		}
		closedir(d);
		return;
	}

	long maxfd = sysconf(_SC_OPEN_MAX);

	if (maxfd < 0 || maxfd > 65536)
		maxfd = 65536;
	for (int fd = 3; fd < (int)maxfd; fd++) {
		if (fd != keep_fd)
			close(fd);
	}
}

static void redirect_fd_devnull(int target_fd, int flags)
{
	int devnull = open("/dev/null", flags);

	if (devnull >= 0) {
		if (devnull != target_fd) {
			(void)dup2(devnull, target_fd);
			close(devnull);
		}
	}
}

static void write_ready_status(int ready_fd, uint8_t code, int32_t err)
{
	if (ready_fd < 0)
		return;
	uint8_t buf[5];
	ssize_t n;

	buf[0] = code;
	memcpy(buf + 1, &err, sizeof(err));
	n = write(ready_fd, buf, code == 'R' ? 1 : sizeof(buf));
	(void)n;
	close(ready_fd);
}

static int init_unix_listener(struct muxd_state *st)
{
	struct sockaddr_un su;
	struct stat sb;
	int fd;

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -errno;
	rdfi_mux_set_cloexec(fd);
	rdfi_mux_set_nonblock(fd);

	memset(&su, 0, sizeof(su));
	su.sun_family = AF_UNIX;
	snprintf(su.sun_path, sizeof(su.sun_path), "%s", st->sock_path);

	(void)unlink(st->sock_path);
	if (bind(fd, (struct sockaddr *)&su, sizeof(su)) != 0) {
		int err = errno;

		close(fd);
		return -err;
	}
	(void)chmod(st->sock_path, 0600);
	if (listen(fd, 128) != 0) {
		int err = errno;

		(void)unlink(st->sock_path);
		close(fd);
		return -err;
	}
	if (lstat(st->sock_path, &sb) == 0)
		st->sock_ino = sb.st_ino;
	st->listen_fd = fd;
	return 0;
}

int main(int argc, char **argv)
{
	const char *sock_path = NULL;
	const char *lock_path = NULL;
	const char *domain_arg = NULL;
	const char *lf_path = NULL;
	unsigned int mux_port = RDFI_MUX_DEFAULT_PORT;
	unsigned int grace_ms = RDFI_MUX_DEFAULT_GRACE_MS;
	int ready_fd = -1;
	bool foreground = false;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--sock") && i + 1 < argc)
			sock_path = argv[++i];
		else if (!strcmp(argv[i], "--lock") && i + 1 < argc)
			lock_path = argv[++i];
		else if (!strcmp(argv[i], "--domain") && i + 1 < argc)
			domain_arg = argv[++i];
		else if (!strcmp(argv[i], "--port") && i + 1 < argc)
			mux_port = (unsigned int)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--grace-ms") && i + 1 < argc)
			grace_ms = (unsigned int)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--ready-fd") && i + 1 < argc)
			ready_fd = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--libfabric") && i + 1 < argc)
			lf_path = argv[++i];
		else if (!strcmp(argv[i], "--foreground"))
			foreground = true;
	}

	if (!sock_path || !*sock_path) {
		fprintf(stderr, "rdmany-muxd: --sock <path> is required\n");
		write_ready_status(ready_fd, 'E', EINVAL);
		return 1;
	}

	/*
	 * Detach into our own session BEFORE dlopen()ing libfabric/verbs so the
	 * spawning rank can reap immediately (0 zombies) and SIGKILL/SIGINT on a
	 * single rank never takes down the shared daemon.
	 */
	if (!foreground) {
		pid_t pid = fork();

		if (pid < 0) {
			write_ready_status(ready_fd, 'E', errno);
			return 1;
		}
		if (pid > 0)
			_exit(0);
		(void)setsid();
		if (chdir("/") != 0) {
			/* best effort */
		}
		redirect_fd_devnull(STDIN_FILENO, O_RDONLY);
		redirect_fd_devnull(STDOUT_FILENO, O_WRONLY);
	}

	/* Close every inherited FD >= 3 (including high FDs) except ready_fd. */
	close_extra_fds(ready_fd);

	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);

	/* Ensure the real rdmany endpoint inside this daemon never recurses into mux mode. */
	setenv("FI_RDMANY_MUX", "off", 1);

	struct muxd_state st;

	memset(&st, 0, sizeof(st));
	st.sock_path = sock_path;
	st.lock_path = lock_path;
	st.listen_fd = -1;
	st.grace_ms = grace_ms;
	st.next_vport_host = RDFI_MUX_VPORT_MIN;

	int rc = load_libfabric(lf_path);

	if (rc != 0) {
		write_ready_status(ready_fd, 'E', -rc);
		return 1;
	}

	rc = init_rdma(&st, domain_arg, (uint16_t)mux_port);
	if (rc != 0) {
		write_ready_status(ready_fd, 'E', -rc);
		cleanup_all(&st, false);
		return 1;
	}

	rc = init_unix_listener(&st);
	if (rc != 0) {
		fprintf(stderr, "rdmany-muxd: cannot bind Unix socket %s: %s\n",
			sock_path, strerror(-rc));
		write_ready_status(ready_fd, 'E', -rc);
		cleanup_all(&st, false);
		return 1;
	}

	st.last_active_ms = rdfi_mux_now_ms();
	st.idle_since_ms = st.last_active_ms;

	if (!foreground)
		redirect_fd_devnull(STDERR_FILENO, O_WRONLY);

	write_ready_status(ready_fd, 'R', 0);
	ready_fd = -1;

	/* Main non-blocking event loop. */
	uint32_t spin = 0;

	while (!g_stop) {
		bool active = false;

		if (drain_client_rings(&st))
			active = true;
		if (poll_rdma_rx(&st))
			active = true;
		if (poll_rdma_tx(&st))
			active = true;

		uint64_t now = rdfi_mux_now_ms();

		if (active) {
			st.last_active_ms = now;
			if ((++spin & 31u) == 0)
				poll_sockets(&st, 0);
			continue;
		}

		if (st.nclients == 0 && st.npending == 0 &&
		    st.tx_in_flight == 0 && !st.rtx_head) {
			if (st.idle_since_ms == 0)
				st.idle_since_ms = now;
			if (now - st.idle_since_ms >= st.grace_ms)
				break;
		} else {
			st.idle_since_ms = 0;
		}

		if (now - st.last_active_ms < 2u || st.tx_in_flight > 0 || st.rtx_head) {
			poll_sockets(&st, 0);
		} else {
			set_all_sleeping(&st, 1u);
			if (!has_any_client_tx(&st))
				poll_sockets(&st, 1);
			set_all_sleeping(&st, 0u);
		}
	}

	cleanup_all(&st, true);
	return 0;
}
