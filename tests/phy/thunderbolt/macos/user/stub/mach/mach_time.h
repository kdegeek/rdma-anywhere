/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* macos/tests/stub/mach/mach_time.h - NOT Apple's header (macos/tests/stub/README) */
#ifndef KEXT_STUB_MACH_TIME_H
#define KEXT_STUB_MACH_TIME_H
#include <stdint.h>
#include <mach/mach.h>
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t;
uint64_t mach_absolute_time(void);
kern_return_t mach_timebase_info(mach_timebase_info_data_t *info);
#endif
