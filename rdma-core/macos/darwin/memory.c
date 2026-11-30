// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * Fork support, where madvise() has no MADV_DONTFORK.
 *
 * Replaces memory.c, which keeps a tree of the registered ranges and marks
 * them MADV_DONTFORK, so that a child does not share pages a device writes
 * into. That advice does not exist here: the library cannot give it, and
 * the range calls do nothing, as upstream's do before ibv_fork_init().
 *
 * What the library can still say depends on the providers. One that keeps
 * its mappings out of a child and hands no page of the caller's to a device
 * makes fork() safe by itself, the case upstream answers with
 * IBV_FORK_UNNEEDED; each provider says whether it is such a one
 * (fork_unneeded in <infiniband/darwin.h>, asked through darwin/ibdev.c).
 */
#define _GNU_SOURCE
#include <config.h>

#include <errno.h>
#include <stddef.h>

#include <infiniband/driver.h>

#include "darwin_priv.h"

/*
 * The library's answer about fork(), made here and nowhere else: the rule is
 * provisional, and changing it must take one edit, in this function.
 *
 * Today: IBV_FORK_UNNEEDED when at least one provider is registered and
 * every registered provider says fork() needs no advice with it; otherwise
 * IBV_FORK_DISABLED, which ibv_fork_init() turns into ENOSYS, as upstream's
 * fails when the kernel refuses the advice. Asked anew at each call: a
 * provider's answer may follow its environment, and a provider loaded as a
 * plug-in registers only when the library first lists devices.
 */
static enum ibv_fork_status fork_status(void)
{
	unsigned int yes, registered;

	registered = verbs_darwin_fork_answers(&yes);
	if (registered && yes == registered)
		return IBV_FORK_UNNEEDED;
	return IBV_FORK_DISABLED;
}

int ibv_fork_init(void)
{
	/* As upstream's: 0 at once when fork support is not needed. */
	return fork_status() == IBV_FORK_UNNEEDED ? 0 : ENOSYS;
}

enum ibv_fork_status ibv_is_fork_initialized(void)
{
	return fork_status();
}

int ibv_dontfork_range(void *base, size_t size)
{
	return 0;
}

int ibv_dofork_range(void *base, size_t size)
{
	return 0;
}
