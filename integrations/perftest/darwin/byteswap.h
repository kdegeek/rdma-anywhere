/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* Stand-in for glibc's <byteswap.h>, absent on macOS: bswap_16/32/64. */
#ifndef PERFTEST_DARWIN_BYTESWAP_H
#define PERFTEST_DARWIN_BYTESWAP_H

#include <stdint.h>

#define bswap_16(x) __builtin_bswap16((uint16_t)(x))
#define bswap_32(x) __builtin_bswap32((uint32_t)(x))
#define bswap_64(x) __builtin_bswap64((uint64_t)(x))

#endif /* PERFTEST_DARWIN_BYTESWAP_H */
