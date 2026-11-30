// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * The "files" the library reads under a device, where there is no sysfs.
 *
 * Replaces sysfs.c. The library reads a device's GIDs, GID types, network
 * devices, P_Keys, node GUID and modalias, and ibv_devinfo its board id,
 * through the readers below, by the paths they have in sysfs on Linux
 * (cmd_device.c, verbs.c, device.c, init.c, examples/devinfo.c). Here a
 * path under the directory the layer gave a device (its ibdev_path,
 * darwin/ibdev.c) is answered by the device's provider (read_attr() of
 * <infiniband/darwin.h>), with the return conventions of upstream's
 * readers. Nothing is read from the file system: any other path fails with
 * ENOENT.
 */
#define _GNU_SOURCE
#include <config.h>

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <infiniband/driver.h>
#include <infiniband/darwin.h>

#include "darwin_priv.h"

/* As large as a sysfs attribute can be: one page */
#define DARWIN_ATTR_MAX 4096

const char *ibv_get_sysfs_path(void)
{
	/*
	 * It only shapes the paths the library builds (ibdev_path, dev_path),
	 * as on Linux; nothing below it is ever read. SYSFS_PATH is not
	 * followed: there is no tree to point it at.
	 */
	return "/sys";
}

/*
 * The part of a path below a device's directory, as read_attr() is given
 * it: no leading, trailing or doubled slash.
 */
static bool rel_path(const char *in, char *out, size_t size)
{
	size_t len = 0;

	while (*in == '/')
		in++;
	for (; *in; in++) {
		if (*in == '/' && (in[1] == '/' || in[1] == '\0'))
			continue;
		if (len + 1 >= size)
			return false;
		out[len++] = *in;
	}
	out[len] = '\0';
	return len != 0;
}

static bool is_gid_type(const char *rel)
{
	unsigned int port, gid_index;
	char end;

	return sscanf(rel, "ports/%u/gid_attrs/types/%u%c", &port, &gid_index,
		      &end) == 2;
}

/*
 * Reads tail (below the device's directory) from the provider of the
 * device ref holds, and lets ref go. As upstream's reader: returns the
 * length with the trailing newline removed and buf NUL-terminated, or -1
 * with errno set; fails when the text and its newline do not fit in size
 * bytes; leaves errno alone on success.
 */
static int read_dev_attr(struct verbs_darwin_ref *ref, const char *tail,
			 char *buf, size_t size)
{
	char text[DARWIN_ATTR_MAX];
	char rel[IBV_SYSFS_PATH_MAX];
	int saved = errno;
	bool asked = false;
	ssize_t len = -1;
	int err = ENOENT;

	if (ref->dops->read_attr && rel_path(tail, rel, sizeof(rel))) {
		errno = 0;
		len = ref->dops->read_attr(ref->provider_data, rel, text,
					   sizeof(text));
		err = errno;
		asked = true;
	}
	verbs_darwin_put(ref);

	if (len < 0) {
		if (!err)
			err = EIO;
		/*
		 * Linux makes gid_attrs/types/<n> for every GID and fails its
		 * read with EINVAL where a GID has no type (an InfiniBand
		 * port); query_sysfs_gid_type() (cmd_device.c) takes EINVAL
		 * as "IB/RoCE v1". A provider without such a file means the
		 * same, and the question must not go on to opendir() a real
		 * directory.
		 */
		if (asked && err == ENOENT && is_gid_type(rel))
			err = EINVAL;
		errno = err;
		return -1;
	}
	if (len >= (ssize_t)sizeof(text)) {
		errno = EOVERFLOW;
		return -1;
	}
	text[len] = '\0';
	if (len && text[len - 1] == '\n')
		text[--len] = '\0';

	/* read(2) of zero bytes, as upstream's reader does it */
	if (!size) {
		errno = saved;
		return 0;
	}
	/* Upstream would read size bytes and find no newline at the end. */
	if ((size_t)len >= size) {
		errno = EOVERFLOW;
		return -1;
	}
	memcpy(buf, text, len + 1);
	errno = saved;
	return (int)len;
}

static int read_path(const char *path, char *buf, size_t size)
{
	struct verbs_darwin_ref ref;
	const char *tail;

	if (verbs_darwin_get_by_path(path, &tail, &ref)) {
		errno = ENOENT;
		return -1;
	}
	return read_dev_attr(&ref, tail, buf, size);
}

int ibv_read_sysfs_file_at(int dirfd, const char *file, char *buf, size_t size)
{
	/*
	 * init.c calls this with the descriptor of a directory of
	 * /sys/class/infiniband_verbs, only from its own scan, which finds
	 * nothing here. An absolute path is resolved as by
	 * ibv_read_sysfs_file(), which upstream's calls with AT_FDCWD.
	 */
	if (!file || file[0] != '/') {
		errno = ENOENT;
		return -1;
	}
	return read_path(file, buf, size);
}

int ibv_read_sysfs_file(const char *dir, const char *file,
			char *buf, size_t size)
{
	char *path;
	int res;
	int err;

	if (asprintf(&path, "%s/%s", dir, file) < 0)
		return -1;

	res = read_path(path, buf, size);
	err = errno;
	free(path);
	errno = err;
	return res;
}

int ibv_read_ibdev_sysfs_file(char *buf, size_t size,
			      struct verbs_sysfs_dev *sysfs_dev,
			      const char *fnfmt, ...)
{
	struct verbs_darwin_ref ref;
	char *rel;
	va_list va;
	int res;
	int err;

	if (!sysfs_dev) {
		errno = EINVAL;
		return -1;
	}

	va_start(va, fnfmt);
	if (vasprintf(&rel, fnfmt, va) < 0) {
		va_end(va);
		return -1;
	}
	va_end(va);

	/*
	 * By the record rather than its ibdev_path: a record stands for one
	 * appearance of a device, and one that went away answers nothing,
	 * even when a device of the same name has come back.
	 */
	if (verbs_darwin_get_by_sysfs(sysfs_dev, &ref)) {
		free(rel);
		errno = ENOENT;
		return -1;
	}
	res = read_dev_attr(&ref, rel, buf, size);
	err = errno;
	free(rel);
	errno = err;
	return res;
}
