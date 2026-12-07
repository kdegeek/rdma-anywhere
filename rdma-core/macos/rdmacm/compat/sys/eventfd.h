/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * Stand-in for Linux's <sys/eventfd.h>, for librdmacm's examples on macOS (rping wakes its event thread with one:
 * it writes eight bytes to it and the thread's poll() sees it readable). What they use, and only that: one descriptor
 * that a write makes readable, here a UDP socket on the loopback address connected to itself (each write is a
 * datagram to itself). The counter's semantics are not kept.
 */
#ifndef RDMANY_DARWIN_SYS_EVENTFD_H
#define RDMANY_DARWIN_SYS_EVENTFD_H

#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#define EFD_NONBLOCK O_NONBLOCK
#define EFD_CLOEXEC 0x80000		/* taken by fcntl below; any value apart from O_NONBLOCK */
#define EFD_SEMAPHORE 1

typedef uint64_t eventfd_t;

static inline int eventfd(unsigned int initval, int flags)
{
	struct sockaddr_in a;
	socklen_t len = sizeof(a);
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	if (fd < 0)
		return -1;
	memset(&a, 0, sizeof(a));
	a.sin_len = sizeof(a);
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) || getsockname(fd, (struct sockaddr *)&a, &len) ||
	    connect(fd, (struct sockaddr *)&a, sizeof(a))) {
		close(fd);
		return -1;
	}
	if (flags & EFD_NONBLOCK)
		fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	if (flags & EFD_CLOEXEC)
		fcntl(fd, F_SETFD, FD_CLOEXEC);
	if (initval) {
		eventfd_t v = initval;

		if (write(fd, &v, sizeof(v)) != (ssize_t)sizeof(v)) {
			close(fd);
			return -1;
		}
	}
	return fd;
}

#endif
