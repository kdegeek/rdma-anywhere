/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * Stand-in for Linux's <asm/byteorder.h> on a little-endian Mac.
 * raw_ethernet_resources.h undefines __LITTLE_ENDIAN just before including
 * this header and expects it back, with the bit-field order of the packet
 * headers it declares (perftest_resources.c includes it; the raw Ethernet
 * tests themselves are not built on macOS).
 */
#ifndef __LITTLE_ENDIAN
#define __LITTLE_ENDIAN 1234
#endif

#ifndef PERFTEST_DARWIN_ASM_BYTEORDER_H
#define PERFTEST_DARWIN_ASM_BYTEORDER_H

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "asm/byteorder.h stand-in: only little-endian Macs"
#endif

#define __LITTLE_ENDIAN_BITFIELD

#endif /* PERFTEST_DARWIN_ASM_BYTEORDER_H */
