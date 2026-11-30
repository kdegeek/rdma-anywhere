// SPDX-License-Identifier: (GPL-2.0 OR Linux-OpenIB)
/*
 * provider_linux.c - the provider `rdmany` on Linux: the system side of its
 * glue (rdmany_sys.h), where a kernel RDMA core is there.
 *
 * The provider is matched to the devices the kernel module rdmany_tb
 * registers (each has a parent that carries the modalias "rdmany:..."), and
 * every object the application sees is made through the kernel's commands:
 * that gives each a handle and a number, checks a queue pair's transitions
 * as the kernel's core defines them, counts pinned memory against the
 * caller's limit, and lets the kernel undo everything when the process dies.
 *
 * A cable's lanes are owned by a context of the provider's own on the
 * device, opened here when the glue asks for the cable: the engine's Linux
 * link reaches the rings through that context's descriptor (the module's
 * one driver command, and mappings by the keys a claim returns).
 */
#include <config.h>

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <infiniband/driver.h>
#include <infiniband/cmd_ioctl.h>
#include <rdma/ib_user_ioctl_cmds.h>

#include "rdmany_priv.h"
#include "rdmany_sys.h"
#include "tb_link_linux_dev.h"

_Static_assert(RDMANY_MAX_SGE <= RDMANY_TB_MAX_SGE && RDMANY_MAX_WR <= RDMANY_TB_MAX_WR &&
	       RDMANY_MAX_INLINE <= RDMANY_TB_MAX_INLINE,
	       "the provider promises more than the kernel module takes");
_Static_assert(RDMANY_SYS_ABI_MIN == RDMANY_TB_UVERBS_ABI_VERSION && RDMANY_SYS_ABI_MAX == RDMANY_TB_UVERBS_ABI_VERSION,
	       "the interface version in rdmany_sys.h is not the kernel module's");

/* the engine's back ends over its Linux link */
extern const struct rdmany_backend_ops rdmany_backend_tb, rdmany_backend_tb_lanes, rdmany_backend_tb_route;

struct rdmany_sys_ctx {
	struct rdmany_tb_alloc_ucontext_resp pos;	/* what the kernel said of the cable position */
};

struct rdmany_sys_cable {
	struct ibv_context *hold;	/* the provider's own context on the device: it owns the lanes */
	struct rdmany_link_tb_linux_dev rc;		/* what the engine's link driver reaches the kernel through */
	char spec[32];			/* the link's name for the engine: "rc:<address of rc>" */
};

/* ---- the driver command, and what the tools ask ----------------------------------------- */

int rdmany_cmd(struct ibv_context *ctx, const void *in, size_t inlen, void *out, size_t outlen)
{
	DECLARE_COMMAND_BUFFER(cmdb, UVERBS_OBJECT_DEVICE, RDMANY_TB_METHOD_CMD, 2);
	int ret;

	fill_attr_in(cmdb, RDMANY_TB_ATTR_CMD_IN, in, inlen);
	if (out)
		fill_attr_out(cmdb, RDMANY_TB_ATTR_CMD_OUT, out, outlen);
	ret = execute_ioctl(ctx, cmdb);
	return ret > 0 ? -ret : ret;
}

static int rdmany_cmd_cb(void *ctx, const void *in, size_t inlen, void *out, size_t outlen)
{
	return rdmany_cmd(ctx, in, inlen, out, outlen);
}

const struct rdmany_tb_alloc_ucontext_resp *rdmany_position(struct ibv_context *ctx)
{
	struct rdmany_sys_ctx *sys = rdmany_context_sys(ctx);

	return sys ? &sys->pos : NULL;
}

/* ---- the device and the context ----------------------------------------------------------- */

/* The module gives each of its devices a parent that carries this modalias. Never a match by name. */
const struct verbs_match_ent rdmany_sys_match_table[] = {
	VERBS_MODALIAS_MATCH("rdmany:*", NULL),
	{}
};

/* Which end of its cable the position is: 1 where this host's domain UUID is the lower, as the module's LID says. */
static unsigned int pos_end(const struct rdmany_tb_alloc_ucontext_resp *pos)
{
	return memcmp(pos->local_uuid, pos->remote_uuid, 16) < 0 ? 1 : 2;
}

int rdmany_sys_context_init(struct verbs_context *vctx, struct rdmany_sys_ctx **out, unsigned int *port,
			    unsigned int *peer_port)
{
	struct {
		struct ib_uverbs_get_context_resp ibv_resp;
		struct rdmany_tb_alloc_ucontext_resp drv;
	} resp = {};
	struct ibv_get_context cmd;
	struct rdmany_sys_ctx *sys = calloc(1, sizeof(*sys));
	int ret;

	if (!sys)
		return ENOMEM;
	ret = ibv_cmd_get_context(vctx, &cmd, sizeof(cmd), NULL, &resp.ibv_resp, sizeof(resp));
	if (ret) {
		free(sys);
		return ret > 0 ? ret : errno ? errno : EIO;
	}
	if (resp.drv.abi != RDMANY_TB_UVERBS_ABI_VERSION) {
		verbs_err(vctx, "rdmany: the kernel module speaks interface %u, this provider %u\n",
			  resp.drv.abi, RDMANY_TB_UVERBS_ABI_VERSION);
		free(sys);
		return EPROTO;
	}
	sys->pos = resp.drv;
	*port = pos_end(&sys->pos);
	*peer_port = 3 - *port;
	*out = sys;
	return 0;
}

void rdmany_sys_context_fini(struct rdmany_sys_ctx *sys)
{
	free(sys);	/* the kernel's context goes with the descriptor, which the library closes */
}

int rdmany_sys_query_device_ex(struct ibv_context *context, const struct ibv_query_device_ex_input *input,
			       struct ibv_device_attr_ex *attr, size_t attr_size)
{
	struct ib_uverbs_ex_query_device_resp resp;
	size_t resp_size = sizeof(resp);

	return ibv_cmd_query_device_any(context, input, attr, attr_size, &resp, &resp_size);
}

int rdmany_sys_query_port(struct ibv_context *context, uint8_t port, struct ibv_port_attr *attr)
{
	struct ibv_query_port cmd;

	return ibv_cmd_query_port(context, port, attr, &cmd, sizeof(cmd));
}

/* ---- objects: the kernel's commands ---------------------------------------------------------- */

int rdmany_sys_alloc_pd(struct ibv_context *context, struct ibv_pd *pd)
{
	struct ib_uverbs_alloc_pd_resp resp;
	struct ibv_alloc_pd cmd;

	return ibv_cmd_alloc_pd(context, pd, &cmd, sizeof(cmd), &resp, sizeof(resp));
}

int rdmany_sys_dealloc_pd(struct ibv_pd *pd)
{
	return ibv_cmd_dealloc_pd(pd);
}

int rdmany_sys_reg_mr(struct ibv_pd *pd, void *addr, size_t length, uint64_t hca_va, int access,
		      struct verbs_mr *vmr)
{
	struct ib_uverbs_reg_mr_resp resp;
	struct ibv_reg_mr cmd;

	return ibv_cmd_reg_mr(pd, addr, length, hca_va, access, vmr, &cmd, sizeof(cmd), &resp, sizeof(resp));
}

int rdmany_sys_dereg_mr(struct verbs_mr *vmr)
{
	return ibv_cmd_dereg_mr(vmr);
}

int rdmany_sys_create_cq(struct ibv_context *context, int cqe, struct ibv_comp_channel *channel, int comp_vector,
			 struct ibv_cq *cq)
{
	struct rdmany_sys_ctx *sys = rdmany_context_sys(context);
	struct ib_uverbs_create_cq_resp resp;
	struct ibv_create_cq cmd;

	if (channel && !(sys && (sys->pos.features & RDMANY_TB_FEAT_CQ_EVENT)))
		return EOPNOTSUPP;	/* a module from before completion events */
	/* the kernel binds its record of the queue to the channel: an event put there names this queue */
	return ibv_cmd_create_cq(context, cqe, channel, comp_vector, cq, &cmd, sizeof(cmd), &resp, sizeof(resp));
}

void rdmany_sys_stop_process(void)
{
	abort();
}

int rdmany_sys_cq_event(struct ibv_cq *cq)
{
	DECLARE_COMMAND_BUFFER(cmdb, UVERBS_OBJECT_DEVICE, RDMANY_TB_METHOD_CQ_EVENT, 1);

	fill_attr_in_obj(cmdb, RDMANY_TB_ATTR_CQ_EVENT_CQ, cq->handle);
	return execute_ioctl(cq->context, cmdb);
}

/* The kernel takes the queue's unread events off its channel, and the stock call waits until the application
 * has acknowledged every event it read (the kernel's count): the glue's own count and table are not needed
 * here. */
int rdmany_sys_destroy_cq(struct ibv_cq *cq)
{
	return ibv_cmd_destroy_cq(cq);
}

int rdmany_sys_cq_waits_for_acks(void)
{
	return 1;
}

int rdmany_sys_create_qp(struct ibv_pd *pd, struct ibv_qp *qp, struct ibv_qp_init_attr *attr, uint32_t qpn)
{
	struct {
		struct ib_uverbs_create_qp_resp ibv_resp;
		struct rdmany_tb_create_qp_resp drv;
	} resp = {};
	struct {
		struct ibv_create_qp ibv_cmd;
		struct rdmany_tb_create_qp drv;
	} cmd = {};

	cmd.drv.qpn = qpn;	/* the kernel records the number it is given */
	return ibv_cmd_create_qp(pd, qp, attr, &cmd.ibv_cmd, sizeof(cmd), &resp.ibv_resp, sizeof(resp));
}

int rdmany_sys_modify_qp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask)
{
	struct ibv_modify_qp cmd = {};

	return ibv_cmd_modify_qp(qp, attr, mask, &cmd, sizeof(cmd));
}

int rdmany_sys_query_qp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask, struct ibv_qp_init_attr *init)
{
	struct ibv_query_qp cmd;

	return ibv_cmd_query_qp(qp, attr, mask, init, &cmd, sizeof(cmd));
}

int rdmany_sys_destroy_qp(struct ibv_qp *qp)
{
	return ibv_cmd_destroy_qp(qp);
}

/* ---- the cable ---------------------------------------------------------------------------------- */

struct rdmany_sys_cable *rdmany_sys_cable_open(struct ibv_device *dev)
{
	struct rdmany_sys_cable *c = calloc(1, sizeof(*c));
	const struct rdmany_sys_ctx *sys;

	if (!c) {
		errno = ENOMEM;
		return NULL;
	}
	c->hold = ibv_open_device(dev);
	if (!c->hold) {
		free(c);
		return NULL;
	}
	sys = rdmany_context_sys(c->hold);
	c->rc.ctx = c->hold;
	c->rc.fd = c->hold->cmd_fd;
	c->rc.cmd = rdmany_cmd_cb;
	memcpy(c->rc.local_uuid, sys->pos.local_uuid, 16);
	memcpy(c->rc.remote_uuid, sys->pos.remote_uuid, 16);
	c->rc.ctrl_vendor = sys->pos.ctrl_vendor;
	c->rc.iommu = sys->pos.iommu;
	c->rc.trust_max = sys->pos.trust_max;
	c->rc.send_first = !!(sys->pos.flags & RDMANY_TB_POS_SEND_FIRST);
	c->rc.keep_paths = !!(sys->pos.flags & RDMANY_TB_POS_KEEP_PATHS);
	c->rc.features = sys->pos.features;
	snprintf(c->rc.name, sizeof(c->rc.name), "%s", ibv_get_device_name(dev));
	snprintf(c->spec, sizeof(c->spec), "rc:%llx", (unsigned long long)(uintptr_t)&c->rc);
	return c;
}

void rdmany_sys_cable_close(struct rdmany_sys_cable *cable)
{
	/* the engine's link has unmapped its lanes and released them: closing frees the device */
	ibv_close_device(cable->hold);
	free(cable);
}

const char *rdmany_sys_cable_spec(const struct rdmany_sys_cable *cable)
{
	return cable->spec;
}

/* What the module said of the position when the provider's own context was opened on it: whether a host is there,
 * the vendor and model the far end announced (the stock driver's XDomain properties: a Mac says Apple and its
 * model, which is all Linux learns of it), and its domain UUID, as the device's `position` attribute prints it; the
 * cable's key and name as the link will compute them (tb_link_linux.c). */
void rdmany_sys_cable_facts(const struct rdmany_sys_cable *cable, struct rdmany_join_pos *f)
{
	const struct rdmany_tb_alloc_ucontext_resp *pos = &rdmany_context_sys(cable->hold)->pos;
	const uint8_t *u = pos->remote_uuid;
	uint32_t port;

	f->present = !!(pos->flags & RDMANY_TB_POS_PRESENT);
	f->peer_vendor = pos->peer_vendor;
	f->peer_device = pos->peer_device;
	snprintf(f->peer, sizeof(f->peer), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
		 u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
	rdmany_link_linux_rc_name(&cable->rc, f->key, sizeof(f->key), &port, &f->cable_id);
	f->end = pos_end(pos);
	f->peer_end = 3 - f->end;
}

void rdmany_sys_cable_arm(struct rdmany_sys_cable *cable)
{
	atomic_store_explicit(&cable->rc.armed, 1, memory_order_release);
}

/* striped: 1, or RDMANY_SYS_JOINED (several cables), the striped back end; 0 the plain one */
const struct rdmany_backend_ops *rdmany_sys_backend(const struct rdmany_sys_cable *cable, int striped)
{
	return striped ? &rdmany_backend_tb_lanes : &rdmany_backend_tb;
}

const struct rdmany_backend_ops *rdmany_sys_route_backend(void)
{
	return &rdmany_backend_tb_route;
}

int rdmany_sys_route_cables(struct rdmany_sys_cable *const *cables, int n)
{
	const char *specs[4];
	int i;

	if (n > 4)
		return E2BIG;
	for (i = 0; i < n; i++)
		specs[i] = cables[i]->spec;
	rdmany_link_tb_linux_dev_cables(specs, i);
	return 0;
}
