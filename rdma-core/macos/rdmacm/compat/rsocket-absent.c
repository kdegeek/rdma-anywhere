/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * rsocket-absent.c - linked into librdmacm's examples on macOS (build-rdmacm-macos.sh), where rsocket.c is not built
 * (epoll and eventfd throughout): the one rsocket name the built examples reference. common.c's do_poll calls
 * rpoll through rs_poll; only rstream and riostream, not built either, call do_poll, so this is never called. It
 * fails as a call to a missing service would. Apple's dynamic loader binds every name at launch, so the name must
 * exist in the program: left undefined (-U), the examples link and then stop at launch.
 */
#include <errno.h>
#include <poll.h>

int rpoll(struct pollfd *fds, nfds_t nfds, int timeout);

int rpoll(struct pollfd *fds, nfds_t nfds, int timeout)
{
	(void)fds;
	(void)nfds;
	(void)timeout;
	errno = ENOSYS;
	return -1;
}
