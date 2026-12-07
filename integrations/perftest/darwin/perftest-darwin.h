/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * perftest on macOS: what glibc gives perftest's sources and macOS does not.
 * Read first in every translation unit (the hand-written config.h includes it;
 * build-perftest-macos.sh passes that config.h with -include). perftest's own
 * files are compiled unchanged.
 *
 * - System headers that glibc reaches through others and macOS does not
 *   (ctype.h: perftest_communication.c includes it on FreeBSD only, and clang
 *   refuses an undeclared function; endian.h for htobe32() and kin), and the
 *   port's darwin-compat.h (s6_addr32).
 * - The CPU affinity interface (cpu_set_t and its macros: sched.h beside this
 *   file; pthread_setaffinity_np here). macOS has no way to bind a thread to a
 *   processor: the calls fail with ENOTSUP (darwin_compat.c), so perftest's
 *   --cpu_affinity and the validators' binding report a failure, as on a
 *   Linux host that forbids them.
 * - mmap's huge-page flags: none on macOS. MAP_HUGETLB is 0, so the huge-page
 *   tries of host_memory.c (data validation only) are ordinary mappings.
 * - __always_inline, as glibc's sys/cdefs.h spells it.
 */
#ifndef PERFTEST_DARWIN_H
#define PERFTEST_DARWIN_H

#ifdef __APPLE__

#include <sys/cdefs.h>
#include <sys/types.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <pthread.h>
#include <sched.h>
#include <netinet/in.h>
#include <arpa/inet.h>
/*
 * The port's stand-ins (compat/darwin of the ported tree): htobe32() and kin,
 * which glibc's headers expose without <endian.h>; s6_addr32, which macOS
 * names only inside its kernel.
 */
#include <endian.h>
#include <darwin-compat.h>

#ifndef MAP_HUGETLB
#define MAP_HUGETLB 0
#endif

#ifndef __always_inline
#define __always_inline inline __attribute__((__always_inline__))
#endif

/*
 * sysconf(_SC_LEVEL1_DCACHE_LINESIZE), glibc's, which perftest_parameters.c
 * reads for its buffers' alignment: macOS's sysconf() has no such name, and
 * an unknown name gives -1, which perftest would take as the size. Every
 * sysconf() of perftest goes through darwin_compat.c, which answers this name
 * from the hw.cachelinesize sysctl and passes the others on.
 */
#ifndef _SC_LEVEL1_DCACHE_LINESIZE
#define _SC_LEVEL1_DCACHE_LINESIZE (-1000)
#endif
long perftest_darwin_sysconf(int name);
#define sysconf(name) perftest_darwin_sysconf(name)

/* Linux's pthread_setaffinity_np: fails with ENOTSUP here (darwin_compat.c). */
int pthread_setaffinity_np(pthread_t thread, size_t size, const cpu_set_t *set);

/*
 * pthread_condattr_setclock(): macOS's condition variables wait on the
 * realtime clock only. perftest asks for CLOCK_MONOTONIC for its reporter
 * thread under --run_infinitely; it gets ENOTSUP (darwin_compat.c) and says
 * so, rather than reports that would all fire at once.
 */
int pthread_condattr_setclock(pthread_condattr_t *attr, clockid_t clock_id);

#endif /* __APPLE__ */

#endif /* PERFTEST_DARWIN_H */
