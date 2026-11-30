/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * tests/kstub/libkern/libkern.h - NOT the Mac's header: for `make shimcheck`
 * only, the C library's snprintf and string functions, which the Mac's
 * libkern.h gives a kernel extension.
 */
#ifndef RTBM_KSTUB_LIBKERN_H
#define RTBM_KSTUB_LIBKERN_H
#include <stdio.h>
#include <string.h>
#endif
