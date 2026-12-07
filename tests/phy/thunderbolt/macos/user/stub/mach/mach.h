/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* macos/tests/stub/mach/mach.h - NOT Apple's header (macos/tests/stub/README) */
#ifndef KEXT_STUB_MACH_H
#define KEXT_STUB_MACH_H
#include <stdint.h>
#define KEXT_STUB 1             /* the test defines the calls below itself (macos/tests/test_kext_claim.c) */
typedef int kern_return_t;
typedef unsigned int mach_port_t;
typedef mach_port_t task_port_t;
typedef unsigned int natural_t;
typedef int boolean_t;
#define KERN_SUCCESS 0
#define KERN_FAILURE 5
mach_port_t mach_task_self(void);
#endif
