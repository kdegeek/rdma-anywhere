/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* Stand-in for glibc's <malloc.h>, absent on macOS: memalign(). */
#ifndef RDMANY_DARWIN_MALLOC_H
#define RDMANY_DARWIN_MALLOC_H

#include <errno.h>
#include <stddef.h>
#include <stdlib.h>

/*
 * memalign() over posix_memalign(). The alignment is raised to the
 * smallest one posix_memalign() accepts; like glibc's, it returns NULL
 * with errno set on failure.
 */
static inline void *memalign(size_t alignment, size_t size)
{
	void *ptr;
	int ret;

	if (alignment < sizeof(void *))
		alignment = sizeof(void *);
	ret = posix_memalign(&ptr, alignment, size);
	if (ret) {
		errno = ret;
		return NULL;
	}
	return ptr;
}

#endif /* RDMANY_DARWIN_MALLOC_H */
