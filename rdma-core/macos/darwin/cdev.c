// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * What stands for a device's uverbs character device, where there is none.
 *
 * Replaces util/open_cdev.c. verbs_open_device() (device.c) opens one
 * descriptor for every device that has a sysfs record, by the record's
 * sysfs_name, and hands it to the provider's alloc_context() as cmd_fd;
 * verbs_uninit_context() closes it. A device of ours gets its provider's
 * cmd_open() if it has one, else an inert descriptor: nothing answers the
 * commands of such a device (darwin/cmd.c), and a provider with no kernel
 * piece neither writes to nor maps cmd_fd. Nothing under /dev/infiniband is
 * ever opened.
 */
#define _GNU_SOURCE
#include <config.h>

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>

#include <util/util.h>
#include <infiniband/driver.h>
#include <infiniband/darwin.h>

#include "darwin_priv.h"

/*
 * The read end of a pipe whose write end is closed: read() returns 0 at
 * once, write() fails with EBADF, mmap() and ioctl() fail, and nothing can
 * raise SIGPIPE, the end that could being closed.
 */
static int open_inert_fd(void)
{
	int fds[2];
	int err;

	if (pipe(fds))
		return -1;
	close(fds[1]);

	if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) == -1) {
		err = errno;
		close(fds[0]);
		errno = err;
		return -1;
	}
	return fds[0];
}

int open_cdev(const char *devname_hint, dev_t cdev)
{
	struct verbs_darwin_ref ref;
	int fd;
	int ret;

	ret = verbs_darwin_get_by_sysfs_name(devname_hint, &ref);
	if (ret) {
		/* Not a device the layer reports, or no longer */
		errno = ret;
		return -1;
	}

	if (ref.dops->cmd_open) {
		errno = 0;
		fd = ref.dops->cmd_open(ref.provider_data);
		if (fd < 0 && !errno)
			errno = ENODEV;
	} else {
		fd = open_inert_fd();
	}
	verbs_darwin_put(&ref);
	if (fd < 0)
		return -1;

	/*
	 * The commands of the context this descriptor will serve find their
	 * provider by it (darwin/cmd.c), as long as the context lives.
	 */
	ret = verbs_darwin_track_cmd_fd(fd, ref.dops, ref.caps);
	if (ret) {
		close(fd);
		errno = ret;
		return -1;
	}
	return fd;
}
