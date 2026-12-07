/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * Read first by every librdmacm source and example built on macOS (rdma-core/macos/build-rdmacm.sh: -include):
 * the names of Linux's that macOS lacks and that librdmacm uses as flags or as an error number only.
 */
#ifndef RDMANY_RDMACM_DARWIN_H
#define RDMANY_RDMACM_DARWIN_H

#include <errno.h>
#include <sys/socket.h>

/* acm.c opens its socket to the ACM service with it: no such service on a Mac, and the descriptor is the
 * process's own either way */
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif

/* cma.c answers it for an internal event it does not know; the manager sends none, and EPROTO is the nearest
 * number macOS has */
#ifndef EBADE
#define EBADE EPROTO
#endif

#endif
