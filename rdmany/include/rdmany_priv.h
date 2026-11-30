/* SPDX-License-Identifier: ((GPL-2.0 WITH Linux-syscall-note) OR Linux-OpenIB) */
/* rdmany_priv.h - the provider `rdmany` on Linux, internal: what the Linux side of its glue
 * (provider_linux.c) gives the engine's link driver and the test tools. Not an installed header. */
#ifndef RDMANY_PRIV_H
#define RDMANY_PRIV_H

#include <stddef.h>
#include <infiniband/verbs.h>
#include "rdmany-abi.h"

/* One command of rdmany-abi.h on the device's descriptor. 0, or a negative errno. */
int rdmany_cmd(struct ibv_context *ctx, const void *in, size_t inlen, void *out, size_t outlen);
/* What the kernel said of the cable position when the context was opened; NULL if `ctx` is not ours. */
const struct rdmany_tb_alloc_ucontext_resp *rdmany_position(struct ibv_context *ctx);
/* From the common glue (provider.c), for the trials: what it counts of a live queue's completion events (put
 * on its channel, handed to the application) and the library's count of acknowledgements; and in *glue_waits
 * the number of destructions at which the glue itself waited for acknowledgements, in this process
 * (RDMANY_TEST_GLUE_EVENT_COUNT=1 on Linux). `cq` may be NULL for that number alone. 0, or EINVAL if the
 * queue is not this provider's. */
int rdmany_debug_cq_events(struct ibv_cq *cq, uint32_t *written, uint32_t *read, uint32_t *acked,
			   unsigned int *glue_waits);

#endif
