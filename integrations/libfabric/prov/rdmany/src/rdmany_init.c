// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * rdmany_init.c - the provider's entry point, parameters, fi_getinfo (one
 * domain per verbs device), the fabric, the domain (verbs context, PD, GID,
 * designated address), and the util CQ, counter and AV it hands out.
 */
#include "rdmany_fi.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <string.h>

struct rdfi_params rdfi_params = {
	.mux_port = 19488,
	.mux_grace_ms = 500,
	.gid_index = -1,
	.buf_size = 65536,
	.rx_depth = 32,
};

/* ---- attributes ---------------------------------------------------------- */

#define RDFI_TX_CAPS	(OFI_TX_MSG_CAPS | FI_TAGGED)
#define RDFI_RX_CAPS	(OFI_RX_MSG_CAPS | FI_TAGGED | FI_DIRECTED_RECV | \
			 FI_MULTI_RECV | FI_SOURCE)
#define RDFI_DOMAIN_CAPS (FI_LOCAL_COMM | FI_REMOTE_COMM)
#define RDFI_TX_OP_FLAGS (FI_COMPLETION | FI_INJECT | FI_INJECT_COMPLETE | \
			  FI_TRANSMIT_COMPLETE | FI_DELIVERY_COMPLETE | \
			  FI_MATCH_COMPLETE)
#define RDFI_RX_OP_FLAGS (FI_COMPLETION | FI_MULTI_RECV)

static struct fi_tx_attr rdfi_tx_attr = {
	.caps = RDFI_TX_CAPS,
	.op_flags = RDFI_TX_OP_FLAGS,
	.msg_order = FI_ORDER_SAS,
	.inject_size = RDFI_INJECT_SIZE,
	.size = RDFI_TX_SIZE,
	.iov_limit = RDFI_IOV_LIMIT,
};

static struct fi_rx_attr rdfi_rx_attr = {
	.caps = RDFI_RX_CAPS,
	.op_flags = RDFI_RX_OP_FLAGS,
	.msg_order = FI_ORDER_SAS,
	.size = RDFI_RX_SIZE,
	.iov_limit = RDFI_IOV_LIMIT,
};

static struct fi_ep_attr rdfi_ep_attr = {
	.type = FI_EP_RDM,
	.protocol = FI_PROTO_UNSPEC,
	.protocol_version = RDFI_WIRE_VERSION,
	.max_msg_size = RDFI_MAX_MSG,
	.mem_tag_format = FI_TAG_GENERIC,
	.tx_ctx_cnt = 1,
	.rx_ctx_cnt = 1,
};

static struct fi_domain_attr rdfi_domain_attr = {
	.caps = RDFI_DOMAIN_CAPS,
	.name = NULL,			/* the verbs device's name, per entry */
	.threading = FI_THREAD_SAFE,
	.control_progress = FI_PROGRESS_AUTO,
	.data_progress = FI_PROGRESS_MANUAL,
	.resource_mgmt = FI_RM_ENABLED,
	.av_type = FI_AV_UNSPEC,
	.mr_mode = 0,
	.mr_key_size = sizeof(uint64_t),
	.cq_data_size = sizeof(uint64_t),
	.cq_cnt = 256,
	.ep_cnt = 256,
	.tx_ctx_cnt = 256,
	.rx_ctx_cnt = 256,
	.max_ep_tx_ctx = 1,
	.max_ep_rx_ctx = 1,
	.cntr_cnt = 256,
	.mr_iov_limit = 1,
	.mr_cnt = 4096,
	.max_err_data = 0,
};

static struct fi_fabric_attr rdfi_fabric_attr = {
	.name = RDFI_PROV_NAME,
	.prov_version = RDFI_PROV_VERSION,
};

static struct fi_info rdfi_info_template = {
	.caps = RDFI_DOMAIN_CAPS | RDFI_TX_CAPS | RDFI_RX_CAPS,
	.addr_format = FI_SOCKADDR_IN,
	.tx_attr = &rdfi_tx_attr,
	.rx_attr = &rdfi_rx_attr,
	.ep_attr = &rdfi_ep_attr,
	.domain_attr = &rdfi_domain_attr,
	.fabric_attr = &rdfi_fabric_attr,
};

struct util_prov rdfi_util_prov = {
	.prov = &rdfi_prov,
	.info = NULL,			/* built at the first fi_getinfo */
	.flags = 0,
};

/* ---- one fi_info per verbs device ---------------------------------------- */

static pthread_once_t info_once = PTHREAD_ONCE_INIT;

bool rdfi_device_wanted(const char *name)
{
	const char *list = rdfi_params.devices, *p;
	size_t n = strlen(name);

	if (!list || !*list)
		return true;
	for (p = list; p && *p; ) {
		const char *end = strchr(p, ',');
		size_t len = end ? (size_t)(end - p) : strlen(p);

		if (len == n && !strncmp(p, name, n))
			return true;
		p = end ? end + 1 : NULL;
	}
	return false;
}

/* The devices are listed, never opened, here: opening an engine device can
 * announce this process to the peer. Only a device with a key rule for the
 * set-up's proof is offered (rdfi_key_rule): one that would be refused at
 * fi_domain is left out here, so that a program that takes the first entry
 * (MPI does) does not take it. One line says so when FI_RDMANY_DEVICES names
 * it; a device the variable does not name (another vendor's adapter) is left
 * out quietly, at the info log level. */
static void info_build_once(void)
{
	struct ibv_device **list;
	struct fi_info *head = NULL, **tail = &head, *info;
	int n, i;

	if (rdfi_verbs_load())
		return;
	list = rdfi_v.get_device_list(&n);
	if (!list)
		return;
	for (i = 0; i < n; i++) {
		const char *name = rdfi_v.get_device_name(list[i]);

		char why[256];

		if (!name || strlen(name) >= RDFI_DEVNAME_MAX || !rdfi_device_wanted(name))
			continue;
		if (rdfi_key_rule(list[i], why, sizeof(why)) && !rdfi_test_getinfo_all()) {
			if (rdfi_params.devices && *rdfi_params.devices)
				fprintf(stderr, "libfabric provider rdmany: device %s not offered: it has no cable key for "
					"the set-up's proof: %s\n", name, why);
			else
				RDFI_INFO(FI_LOG_CORE, "device %s not offered: it has no cable key for the set-up's "
					  "proof: %s\n", name, why);
			continue;
		}
		info = fi_dupinfo(&rdfi_info_template);
		if (!info)
			break;
		free(info->domain_attr->name);
		info->domain_attr->name = strdup(name);
		*tail = info;
		tail = &info->next;
		RDFI_INFO(FI_LOG_CORE, "offering verbs device %s\n", name);
	}
	rdfi_v.free_device_list(list);
	rdfi_util_prov.info = head;
}

int rdfi_getinfo(uint32_t version, const char *node, const char *service,
		 uint64_t flags, const struct fi_info *hints, struct fi_info **info)
{
	struct fi_info *cur;
	int ret;

	pthread_once(&info_once, info_build_once);
	if (!rdfi_util_prov.info)
		return -FI_ENODATA;

	ret = util_getinfo(&rdfi_util_prov, version, node, service, flags,
			   hints, info);
	if (ret)
		return ret;

	for (cur = *info; cur; cur = cur->next) {
		/* A source address derived from the destination is not the
		 * user's choice: the endpoint then binds to the device's
		 * designated address (design 2.2). Consumers expect a source
		 * address in every FI_SOCKADDR_IN entry (MPICH reads it), so the
		 * entry carries FI_RDMANY_ADDR or the unspecified address, port 0:
		 * "the default" to the endpoint. */
		if (!(flags & FI_SOURCE) && !(hints && hints->src_addr)) {
			struct sockaddr_in *sa = calloc(1, sizeof(*sa));

			if (!sa) {
				fi_freeinfo(*info);
				*info = NULL;
				return -FI_ENOMEM;
			}
			sa->sin_family = AF_INET;
			if (rdfi_params.addr && *rdfi_params.addr &&
			    inet_pton(AF_INET, rdfi_params.addr, &sa->sin_addr) != 1)
				sa->sin_addr.s_addr = htonl(INADDR_ANY);
			free(cur->src_addr);
			cur->src_addr = sa;
			cur->src_addrlen = sizeof(*sa);
			cur->addr_format = FI_SOCKADDR_IN;
		}
		/* Without hints the defaults are plain completions, not every
		 * level the provider accepts. */
		if (!hints || !hints->tx_attr)
			cur->tx_attr->op_flags = 0;
		if (!hints || !hints->rx_attr)
			cur->rx_attr->op_flags = 0;
	}
	return 0;
}

/* ---- fabric -------------------------------------------------------------- */

static struct fi_ops_fabric rdfi_fabric_ops = {
	.size = sizeof(struct fi_ops_fabric),
	.domain = rdfi_domain_open,
	.passive_ep = fi_no_passive_ep,
	.eq_open = ofi_eq_create,
	.wait_open = ofi_wait_fd_open,
	.trywait = ofi_trywait,
};

static int rdfi_fabric_close(fid_t fid)
{
	struct util_fabric *fabric = container_of(fid, struct util_fabric, fabric_fid.fid);
	int ret = ofi_fabric_close(fabric);

	if (ret)
		return ret;
	free(fabric);
	return 0;
}

static struct fi_ops rdfi_fabric_fi_ops = {
	.size = sizeof(struct fi_ops),
	.close = rdfi_fabric_close,
	.bind = fi_no_bind,
	.control = fi_no_control,
	.ops_open = fi_no_ops_open,
};

int rdfi_fabric(struct fi_fabric_attr *attr, struct fid_fabric **fabric, void *context)
{
	struct util_fabric *f;
	int ret;

	f = calloc(1, sizeof(*f));
	if (!f)
		return -FI_ENOMEM;
	ret = ofi_fabric_init(&rdfi_prov, &rdfi_fabric_attr, attr, f, context);
	if (ret) {
		free(f);
		return ret;
	}
	*fabric = &f->fabric_fid;
	(*fabric)->fid.ops = &rdfi_fabric_fi_ops;
	(*fabric)->ops = &rdfi_fabric_ops;
	return 0;
}

/* ---- CQ, counter --------------------------------------------------------- */

static int rdfi_cq_open(struct fid_domain *domain, struct fi_cq_attr *attr,
			struct fid_cq **cq_fid, void *context)
{
	struct util_cq *cq;
	int ret;

	/* No wait object yet: a thread asleep on one would not progress the
	 * device (data progress is manual). */
	if (attr->wait_obj != FI_WAIT_NONE && attr->wait_obj != FI_WAIT_YIELD) {
		RDFI_INFO(FI_LOG_CQ, "CQ wait object %d not supported\n", attr->wait_obj);
		return -FI_ENOSYS;
	}
	cq = calloc(1, sizeof(*cq));
	if (!cq)
		return -FI_ENOMEM;
	ret = ofi_cq_init(&rdfi_prov, domain, attr, cq, &ofi_cq_progress, context);
	if (ret) {
		free(cq);
		return ret;
	}
	*cq_fid = &cq->cq_fid;
	return 0;
}

static int rdfi_cntr_open(struct fid_domain *domain, struct fi_cntr_attr *attr,
			  struct fid_cntr **cntr_fid, void *context)
{
	struct util_cntr *cntr;
	int ret;

	if (attr && attr->wait_obj != FI_WAIT_NONE && attr->wait_obj != FI_WAIT_YIELD &&
	    attr->wait_obj != FI_WAIT_UNSPEC) {
		RDFI_INFO(FI_LOG_CNTR, "counter wait object %d not supported\n", attr->wait_obj);
		return -FI_ENOSYS;
	}
	cntr = calloc(1, sizeof(*cntr));
	if (!cntr)
		return -FI_ENOMEM;
	ret = ofi_cntr_init(&rdfi_prov, domain, attr, cntr, &ofi_cntr_progress, context);
	if (ret) {
		free(cntr);
		return ret;
	}
	*cntr_fid = &cntr->cntr_fid;
	return 0;
}

/* ---- AV: libfabric's IP AV, with inserts and removes told to endpoints --- */

static struct fi_ops_av rdfi_av_ops;
static int (*ip_av_insert)(struct fid_av *, const void *, size_t, fi_addr_t *,
			   uint64_t, void *);
static int (*ip_av_insertsvc)(struct fid_av *, const char *, const char *,
			      fi_addr_t *, uint64_t, void *);
static int (*ip_av_insertsym)(struct fid_av *, const char *, size_t, const char *,
			      size_t, fi_addr_t *, uint64_t, void *);
static int (*ip_av_remove)(struct fid_av *, fi_addr_t *, size_t, uint64_t);

static void av_changed(struct fid_av *av_fid, bool removed)
{
	struct util_av *av = container_of(av_fid, struct util_av, av_fid);
	struct dlist_entry *item;

	ofi_genlock_lock(&av->ep_list_lock);
	dlist_foreach(&av->ep_list, item) {
		struct util_ep *uep = container_of(item, struct util_ep, av_entry);

		rdfi_ep_av_changed(container_of(uep, struct rdfi_ep, util_ep), removed);
	}
	ofi_genlock_unlock(&av->ep_list_lock);
}

static bool is_foreign_sockaddr_in(const struct sockaddr_in *sa)
{
	const uint8_t *b = (const uint8_t *)sa;

	if (sa->sin_family == AF_INET)
		return false;
	/* Cross-OS FI_SOCKADDR_IN normalization (Linux uint16_t sin_family=2 -> {2,0};
	 * macOS/BSD uint8_t sin_len (0 or 16) + uint8_t sin_family=2 -> {16|0,2}).
	 * sin_port (bytes 2..3) and sin_addr (bytes 4..7) are identical on both OSes. */
	return ((b[0] == sizeof(*sa) || b[0] == 0) && b[1] == 2) ||
	       (b[0] == 2 && b[1] == 0);
}

static int rdfi_av_insert(struct fid_av *av, const void *addr, size_t count,
			  fi_addr_t *fi_addr, uint64_t flags, void *context)
{
	struct util_av *uav = container_of(av, struct util_av, av_fid);
	struct sockaddr_in stack_buf[64], *norm = NULL;
	const void *use = addr;
	int ret;

	if (addr && count > 0 && uav->addrlen == sizeof(struct sockaddr_in)) {
		const struct sockaddr_in *in = addr;
		bool need = false;
		size_t i;

		for (i = 0; i < count; i++) {
			if (is_foreign_sockaddr_in(&in[i])) {
				need = true;
				break;
			}
		}
		if (need) {
			norm = count <= 64 ? stack_buf : malloc(count * sizeof(*norm));
			if (!norm)
				return -FI_ENOMEM;
			memcpy(norm, in, count * sizeof(*norm));
			for (i = 0; i < count; i++) {
				if (is_foreign_sockaddr_in(&norm[i])) {
#ifdef __APPLE__
					norm[i].sin_len = sizeof(norm[i]);
#endif
					norm[i].sin_family = AF_INET;
				}
			}
			use = norm;
		}
	}

	ret = ip_av_insert(av, use, count, fi_addr, flags, context);
	if (norm && norm != stack_buf)
		free(norm);

	av_changed(av, false);
	return ret;
}

static int rdfi_av_insertsvc(struct fid_av *av, const char *node, const char *service,
			     fi_addr_t *fi_addr, uint64_t flags, void *context)
{
	int ret = ip_av_insertsvc(av, node, service, fi_addr, flags, context);

	av_changed(av, false);
	return ret;
}

static int rdfi_av_insertsym(struct fid_av *av, const char *node, size_t nodecnt,
			     const char *service, size_t svccnt, fi_addr_t *fi_addr,
			     uint64_t flags, void *context)
{
	int ret = ip_av_insertsym(av, node, nodecnt, service, svccnt, fi_addr, flags, context);

	av_changed(av, false);
	return ret;
}

static int rdfi_av_remove(struct fid_av *av, fi_addr_t *fi_addr, size_t count, uint64_t flags)
{
	int ret = ip_av_remove(av, fi_addr, count, flags);

	av_changed(av, true);
	return ret;
}

static pthread_mutex_t av_ops_lock = PTHREAD_MUTEX_INITIALIZER;

int rdfi_av_open(struct fid_domain *domain, struct fi_av_attr *attr,
		 struct fid_av **av, void *context)
{
	int ret = ofi_ip_av_create(domain, attr, av, context);

	if (ret)
		return ret;
	pthread_mutex_lock(&av_ops_lock);
	if (!ip_av_insert) {
		rdfi_av_ops = *(*av)->ops;
		ip_av_insert = rdfi_av_ops.insert;
		ip_av_insertsvc = rdfi_av_ops.insertsvc;
		ip_av_insertsym = rdfi_av_ops.insertsym;
		ip_av_remove = rdfi_av_ops.remove;
		rdfi_av_ops.insert = rdfi_av_insert;
		rdfi_av_ops.insertsvc = rdfi_av_insertsvc;
		rdfi_av_ops.insertsym = rdfi_av_insertsym;
		rdfi_av_ops.remove = rdfi_av_remove;
	}
	pthread_mutex_unlock(&av_ops_lock);
	(*av)->ops = &rdfi_av_ops;
	return 0;
}

/* ---- domain -------------------------------------------------------------- */

static struct fi_ops_domain rdfi_domain_ops = {
	.size = sizeof(struct fi_ops_domain),
	.av_open = rdfi_av_open,
	.cq_open = rdfi_cq_open,
	.endpoint = rdfi_endpoint,
	.scalable_ep = fi_no_scalable_ep,
	.cntr_open = rdfi_cntr_open,
	.poll_open = fi_poll_create,
	.stx_ctx = fi_no_stx_context,
	.srx_ctx = fi_no_srx_context,
	.query_atomic = fi_no_query_atomic,
	.query_collective = fi_no_query_collective,
};

static struct fi_ops_mr rdfi_mr_ops = {
	.size = sizeof(struct fi_ops_mr),
	.reg = ofi_mr_reg,
	.regv = ofi_mr_regv,
	.regattr = ofi_mr_regattr,
};

static int rdfi_domain_close(fid_t fid)
{
	struct rdfi_domain *d = container_of(fid, struct rdfi_domain, util.domain_fid.fid);
	int ret = ofi_domain_close(&d->util);

	if (ret)
		return ret;
	if (d->mux)
		rdfi_mux_domain_close(d);
	if (d->pd)
		rdfi_v.dealloc_pd(d->pd);
	if (d->ctx)
		rdfi_v.close_device(d->ctx);
	pthread_mutex_destroy(&d->bound_lock);
	free(d);
	return 0;
}

static struct fi_ops rdfi_domain_fi_ops = {
	.size = sizeof(struct fi_ops),
	.close = rdfi_domain_close,
	.bind = ofi_domain_bind,
	.control = fi_no_control,
	.ops_open = fi_no_ops_open,
};

static bool is_local_ipv4(struct in_addr a)
{
	struct ifaddrs *ifa, *i;
	bool found = false;

	if (getifaddrs(&ifa))
		return false;
	for (i = ifa; i && !found; i = i->ifa_next) {
		if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET &&
		    ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr == a.s_addr)
			found = true;
	}
	freeifaddrs(ifa);
	return found;
}

/* The first designated address: a GID entry of index 1 or more in the
 * IPv4-mapped form that is an address of a local interface (the synthetic
 * entries are on none). */
static void find_designated(struct rdfi_domain *d, int gid_tbl_len)
{
	static const uint8_t v4mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
	union ibv_gid g;
	struct in_addr a;
	int i;

	for (i = 1; i < gid_tbl_len && i < 16; i++) {
		if (rdfi_v.query_gid(d->ctx, 1, i, &g))
			continue;
		if (memcmp(g.raw, v4mapped, sizeof(v4mapped)))
			continue;
		memcpy(&a.s_addr, g.raw + 12, 4);
		if (!is_local_ipv4(a))
			continue;
		d->designated = a;
		d->have_designated = true;
		return;
	}
}

/*
 * The device's GID table (its entries that hold a GID), and what this end offers a peer at set-up: the GID at
 * FI_RDMANY_GID_INDEX alone when that is given, else every entry in index order, so that the peer can name this end
 * by one that its own device does not have (rdmany_cm.c, cm_peer_gid). Between devices of one host a GID can be
 * shared: on a real cable GID 0 is the host's, the same on every device of the host, and only entries 1 to 3 are the
 * cable position's.
 */
static void read_gids(struct rdfi_domain *d, int gid_tbl_len)
{
	static const uint8_t zero[16];
	union ibv_gid g;
	int i;

	d->ngids = 0;
	d->noffer = 0;
	if (rdfi_params.gid_index >= 0)
		d->offer[d->noffer++] = d->gid;
	for (i = 0; i < gid_tbl_len && i < RDFI_GIDS_MAX; i++) {
		if (rdfi_v.query_gid(d->ctx, 1, i, &g) || !memcmp(g.raw, zero, sizeof(zero)))
			continue;
		d->gids[d->ngids++] = g;
		if (rdfi_params.gid_index < 0 && d->noffer < RDFI_CM_GIDS)
			d->offer[d->noffer++] = g;
	}
	/* a table that answers nothing more than the GID sent from */
	if (!d->noffer)
		d->offer[d->noffer++] = d->gid;
}

/* The device of the domain's name, opened, and its cable's key for the set-up's proof (rdfi_cable_key): a device
 * without one is refused, with one line (always: libfabric logs nothing unless asked). */
static struct ibv_context *open_device_by_name(struct rdfi_domain *d, int *err)
{
	struct ibv_device **list;
	struct ibv_context *ctx = NULL;
	const char *rule = "";
	char why[256];
	int n, i;

	*err = -FI_ENODEV;
	list = rdfi_v.get_device_list(&n);
	if (!list)
		return NULL;
	for (i = 0; i < n; i++) {
		if (!strcmp(rdfi_v.get_device_name(list[i]), d->devname)) {
			errno = 0;
			ctx = rdfi_v.open_device(list[i]);
			if (!ctx && errno == EBUSY)
				*err = -FI_EBUSY;
			break;
		}
	}
	if (ctx && rdfi_cable_key(list[i], ctx, d->cable_key, &d->cable_end, &rule, why, sizeof(why))) {
		fprintf(stderr, "libfabric provider rdmany: device %s refused: it has no cable key for the set-up's proof: "
			"%s\n", d->devname, why);
		rdfi_v.close_device(ctx);
		ctx = NULL;
		*err = -FI_ENODEV;
	} else if (ctx && rdfi_test_print_key()) {
		fprintf(stderr, "libfabric provider rdmany: test: device %s: cable key \"%s\" end %u (rule %s)\n",
			d->devname, d->cable_key, d->cable_end, rule);
	}
	rdfi_v.free_device_list(list);
	return ctx;
}

int rdfi_domain_open(struct fid_fabric *fabric, struct fi_info *info,
		     struct fid_domain **domain, void *context)
{
	struct ibv_port_attr pattr;
	struct rdfi_domain *d;
	int ret;

	ret = ofi_prov_check_info(&rdfi_util_prov, fabric->api_version, info);
	if (ret)
		return ret;
	if (!info->domain_attr || !info->domain_attr->name)
		return -FI_EINVAL;

	d = calloc(1, sizeof(*d));
	if (!d)
		return -FI_ENOMEM;
	ret = ofi_domain_init(fabric, info, &d->util, context, OFI_LOCK_MUTEX);
	if (ret) {
		free(d);
		return ret;
	}
	pthread_mutex_init(&d->bound_lock, NULL);
	snprintf(d->devname, sizeof(d->devname), "%s", info->domain_attr->name);

	{
		enum rdfi_mux_decision mdec = rdfi_mux_mode();

		if (mdec == RDFI_MUX_DEC_ON) {
			ret = rdfi_mux_domain_open(d);
			if (ret)
				goto err;
			goto domain_ready;
		}
		if (mdec == RDFI_MUX_DEC_AUTO && rdfi_mux_try_existing_domain(d) == 0)
			goto domain_ready;

		d->ctx = open_device_by_name(d, &ret);
		if (!d->ctx) {
			if (mdec == RDFI_MUX_DEC_AUTO && ret == -FI_EBUSY) {
				ret = rdfi_mux_domain_open(d);
				if (!ret)
					goto domain_ready;
			}
			RDFI_WARN(FI_LOG_DOMAIN, "cannot open verbs device %s\n", d->devname);
			goto err;
		}
	}
	d->pd = rdfi_v.alloc_pd(d->ctx);
	if (!d->pd) {
		ret = -FI_ENOMEM;
		goto err;
	}
	if (rdfi_v.query_device(d->ctx, &d->dattr)) {
		ret = -FI_EIO;
		goto err;
	}
	memset(&pattr, 0, sizeof(pattr));
	if (rdfi_v.query_port(d->ctx, 1, &pattr)) {
		ret = -FI_EIO;
		goto err;
	}
	if (pattr.state != IBV_PORT_ACTIVE)
		RDFI_WARN(FI_LOG_DOMAIN, "%s: port 1 is not active (state %d)\n",
			  d->devname, pattr.state);
	d->gid_index = rdfi_params.gid_index < 0 ? 0 : rdfi_params.gid_index;
	if (rdfi_v.query_gid(d->ctx, 1, d->gid_index, &d->gid)) {
		RDFI_WARN(FI_LOG_DOMAIN, "%s: no GID at index %d\n", d->devname, d->gid_index);
		ret = -FI_EINVAL;
		goto err;
	}
	find_designated(d, pattr.gid_tbl_len);
	read_gids(d, pattr.gid_tbl_len);

domain_ready:
	*domain = &d->util.domain_fid;
	(*domain)->fid.ops = &rdfi_domain_fi_ops;
	(*domain)->ops = &rdfi_domain_ops;
	(*domain)->mr = &rdfi_mr_ops;
	return 0;
err:
	if (d->mux)
		rdfi_mux_domain_close(d);
	if (d->pd)
		rdfi_v.dealloc_pd(d->pd);
	if (d->ctx)
		rdfi_v.close_device(d->ctx);
	pthread_mutex_destroy(&d->bound_lock);
	ofi_domain_close(&d->util);
	free(d);
	return ret;
}

/* ---- the provider -------------------------------------------------------- */

static void rdfi_fini(void)
{
	fi_freeinfo(rdfi_util_prov.info);
	rdfi_util_prov.info = NULL;
}

struct fi_provider rdfi_prov = {
	.name = RDFI_PROV_NAME,
	.version = RDFI_PROV_VERSION,
	.fi_version = OFI_VERSION_LATEST,
	.getinfo = rdfi_getinfo,
	.fabric = rdfi_fabric,
	.cleanup = rdfi_fini,
};

FI_EXT_INI
{
	int v;

	/* Built against this release's util code and structures: a core older
	 * than that would hand us smaller structures than we read. */
	if (FI_VERSION_LT(fi_version(), OFI_VERSION_LATEST)) {
		fprintf(stderr, "libfabric provider rdmany: built for libfabric %d.%d, "
			"loaded by %d.%d; not registering\n",
			FI_MAJOR_VERSION, FI_MINOR_VERSION,
			FI_MAJOR(fi_version()), FI_MINOR(fi_version()));
		return NULL;
	}

	fi_param_define(&rdfi_prov, "verbs_lib", FI_PARAM_STRING,
			"Verbs library to open (default: libibverbs.so.1 on Linux, "
			"libibverbs-rdma-anywhere.1.dylib on macOS)");
	fi_param_define(&rdfi_prov, "devices", FI_PARAM_STRING,
			"Comma-separated verbs devices offered as domains (default: all)");
	fi_param_define(&rdfi_prov, "addr", FI_PARAM_STRING,
			"IPv4 address endpoints listen on for set-up (default: the "
			"device's first designated address)");
	fi_param_define(&rdfi_prov, "join", FI_PARAM_STRING,
			"Automatic multi-cable link aggregation: auto (default) or off");
	fi_param_define(&rdfi_prov, "mux", FI_PARAM_STRING,
			"Userspace multi-rank cable mux: auto (default), on, or off");
	fi_param_define(&rdfi_prov, "mux_port", FI_PARAM_INT,
			"TCP set-up port for rdmany-muxd (default: 19488)");
	fi_param_define(&rdfi_prov, "mux_bin", FI_PARAM_STRING,
			"Path override for the rdmany-muxd helper binary");
	fi_param_define(&rdfi_prov, "mux_id", FI_PARAM_STRING,
			"Optional scope tag for rdmany-muxd Unix socket isolation");
	fi_param_define(&rdfi_prov, "mux_grace_ms", FI_PARAM_INT,
			"Idle exit grace window in ms for rdmany-muxd (default: 500)");
	fi_param_define(&rdfi_prov, "gid_index", FI_PARAM_INT,
			"GID index used as source and the only one offered to peers (default: "
			"source 0, and every GID of the device offered: a peer names this end by "
			"the first that its own device does not have)");
	fi_param_define(&rdfi_prov, "buf_size", FI_PARAM_SIZE_T,
			"Send and receive buffer size, header included: the eager "
			"limit and segment size (default: 65536)");
	fi_param_define(&rdfi_prov, "rx_depth", FI_PARAM_SIZE_T,
			"Receive buffers posted per connection (default: 32)");

	fi_param_get_str(&rdfi_prov, "verbs_lib", &rdfi_params.verbs_lib);
	fi_param_get_str(&rdfi_prov, "devices", &rdfi_params.devices);
	fi_param_get_str(&rdfi_prov, "addr", &rdfi_params.addr);
	fi_param_get_str(&rdfi_prov, "join", &rdfi_params.join);
	fi_param_get_str(&rdfi_prov, "mux", &rdfi_params.mux);
	fi_param_get_str(&rdfi_prov, "mux_bin", &rdfi_params.mux_bin);
	fi_param_get_str(&rdfi_prov, "mux_id", &rdfi_params.mux_id);
	if (!fi_param_get_int(&rdfi_prov, "mux_port", &v) && v > 0 && v <= 65535)
		rdfi_params.mux_port = (unsigned int)v;
	if (!fi_param_get_int(&rdfi_prov, "mux_grace_ms", &v) && v >= 0 && v <= 600000)
		rdfi_params.mux_grace_ms = (unsigned int)v;
	if (!fi_param_get_int(&rdfi_prov, "gid_index", &v) && v >= 0)
		rdfi_params.gid_index = v;
	fi_param_get_size_t(&rdfi_prov, "buf_size", &rdfi_params.buf_size);
	fi_param_get_size_t(&rdfi_prov, "rx_depth", &rdfi_params.rx_depth);
	if (rdfi_params.buf_size < RDFI_MIN_BUF)
		rdfi_params.buf_size = RDFI_MIN_BUF;
	if (rdfi_params.buf_size > RDFI_MAX_BUF)
		rdfi_params.buf_size = RDFI_MAX_BUF;
	if (rdfi_params.rx_depth < 2)
		rdfi_params.rx_depth = 2;
	if (rdfi_params.rx_depth > 1024)
		rdfi_params.rx_depth = 1024;
	return &rdfi_prov;
}
