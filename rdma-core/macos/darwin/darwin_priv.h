/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * The Darwin layer of libibverbs, as the library's own files and the files
 * of this directory see it. Not installed: providers use
 * <infiniband/darwin.h>.
 */
#ifndef VERBS_DARWIN_PRIV_H
#define VERBS_DARWIN_PRIV_H

#include <stdint.h>
#include <sys/types.h>

struct ibv_context;
struct ib_uverbs_ioctl_hdr;
struct verbs_darwin_ops;
struct verbs_sysfs_dev;

/*
 * In place of ioctl(context->cmd_fd, RDMA_VERBS_IOCTL, hdr) in
 * execute_ioctl() (cmd_ioctl.c). Returns 0, or -1 with errno set.
 */
int verbs_darwin_cmd_ioctl(struct ibv_context *context,
			   struct ib_uverbs_ioctl_hdr *hdr);

/*
 * In place of write(ctx->cmd_fd, req, req_size) in _execute_cmd_write() and
 * _execute_cmd_write_ex() (cmd_fallback.c). Returns req_size, or -1 with
 * errno set.
 */
ssize_t verbs_darwin_cmd_write(struct ibv_context *context, const void *req,
			       size_t req_size);

/*
 * In place of read(channel->fd, &ev, sizeof ev) in ibv_get_cq_event()
 * (verbs.c; a patch of its own, 0002). What read() on a completion channel
 * is with a provider that gives comp_event_alive() (<infiniband/darwin.h>):
 * a record that names a destroyed queue is skipped, never returned. Any
 * other descriptor, or a channel of a provider without that entry: read().
 * Returns as read() does: the record's bytes (at most len), 0, or -1 with
 * errno set (EAGAIN on a non-blocking channel with nothing to hand out,
 * EINTR when a signal interrupts the wait and read() would have stopped).
 */
ssize_t verbs_darwin_comp_read(int fd, void *buf, size_t len);

/*
 * In place of read(context->async_fd, &ev, sizeof ev) in
 * ibv_get_async_event() (device.c; patch 0003). The same for a context's
 * asynchronous descriptor with a provider that gives async_event_alive()
 * (<infiniband/darwin.h>): a record that names a destroyed queue pair or
 * shared receive queue is skipped. Returns as read() does.
 */
ssize_t verbs_darwin_async_read(int fd, void *buf, size_t len);

/*
 * The rest is shared by the files of this directory.
 */

/*
 * One device of a provider, held while its provider_data is in use: a
 * device that stops being reported is forgotten only once every holder
 * has let it go (darwin/ibdev.c).
 */
struct verbs_darwin_ref {
	const struct verbs_darwin_ops *dops;
	void *provider_data;
	uint32_t caps;		/* VERBS_DARWIN_CAP_* */
	void *dev;		/* the layer's record of the device, opaque */
};

/*
 * darwin/ibdev.c. Each get returns 0 with ref held, or an errno value.
 *
 * By a path that starts with a device's ibdev_path and a slash; *rel is
 * set to the rest, from that slash.
 */
int verbs_darwin_get_by_path(const char *path, const char **rel,
			     struct verbs_darwin_ref *ref);
/* By the sysfs_name verbs_open_device() passes to open_cdev(). */
int verbs_darwin_get_by_sysfs_name(const char *sysfs_name,
				   struct verbs_darwin_ref *ref);
/* By the record of one appearance of a device (its ibdev_idx). */
int verbs_darwin_get_by_sysfs(const struct verbs_sysfs_dev *sysfs,
			      struct verbs_darwin_ref *ref);
/* Keeps errno. */
void verbs_darwin_put(struct verbs_darwin_ref *ref);

/*
 * darwin/ibdev.c, for darwin/memory.c. Returns how many providers are
 * registered now, and sets *yes to how many of them answer yes to
 * fork_unneeded() now (<infiniband/darwin.h>; an absent entry is a no).
 */
unsigned int verbs_darwin_fork_answers(unsigned int *yes);

/*
 * darwin/cmd.c. Records fd as the cmd_fd of a context on a device of dops;
 * returns 0 or an errno value. The completion channels made for that
 * context are recorded with the same dops (their reader asks its
 * comp_event_alive()).
 */
int verbs_darwin_track_cmd_fd(int fd, const struct verbs_darwin_ops *dops,
			      uint32_t caps);

/*
 * darwin/cmd.c. Drops what the layer keeps under descriptor number fd, and
 * closes the write side of an event pair whose read side fd is. Meant to be
 * called just before upstream closes fd (ibv_destroy_comp_channel(),
 * verbs_uninit_context()); without that call the layer finds out later by
 * itself. Keeps errno.
 */
void verbs_darwin_fd_forget(int fd);

#endif /* VERBS_DARWIN_PRIV_H */
