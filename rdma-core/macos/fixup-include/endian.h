/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* Stand-in for glibc's <endian.h>, absent on macOS: htobe16() and kin. */
#ifndef RDMANY_DARWIN_ENDIAN_H
#define RDMANY_DARWIN_ENDIAN_H

#include <stdint.h>
/* BYTE_ORDER, LITTLE_ENDIAN, BIG_ENDIAN, PDP_ENDIAN, as glibc's also gives. */
#include <machine/endian.h>

#ifndef __LITTLE_ENDIAN
#define __LITTLE_ENDIAN 1234
#endif
#ifndef __BIG_ENDIAN
#define __BIG_ENDIAN 4321
#endif
#ifndef __PDP_ENDIAN
#define __PDP_ENDIAN 3412
#endif

#ifndef __BYTE_ORDER
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define __BYTE_ORDER __LITTLE_ENDIAN
#elif __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define __BYTE_ORDER __BIG_ENDIAN
#else
#error "endian.h: unknown byte order"
#endif
#endif

/*
 * Each converts to the width of its name first, as glibc's inline
 * functions do through their parameter type. Left to the system if a
 * later SDK brings them.
 */
#ifndef htobe16
#if __BYTE_ORDER == __LITTLE_ENDIAN
#define htobe16(x) __builtin_bswap16((uint16_t)(x))
#define htobe32(x) __builtin_bswap32((uint32_t)(x))
#define htobe64(x) __builtin_bswap64((uint64_t)(x))
#define htole16(x) ((uint16_t)(x))
#define htole32(x) ((uint32_t)(x))
#define htole64(x) ((uint64_t)(x))
#else
#define htobe16(x) ((uint16_t)(x))
#define htobe32(x) ((uint32_t)(x))
#define htobe64(x) ((uint64_t)(x))
#define htole16(x) __builtin_bswap16((uint16_t)(x))
#define htole32(x) __builtin_bswap32((uint32_t)(x))
#define htole64(x) __builtin_bswap64((uint64_t)(x))
#endif

#define be16toh(x) htobe16(x)
#define be32toh(x) htobe32(x)
#define be64toh(x) htobe64(x)
#define le16toh(x) htole16(x)
#define le32toh(x) htole32(x)
#define le64toh(x) htole64(x)
#endif /* htobe16 */

#endif /* RDMANY_DARWIN_ENDIAN_H */
