/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* tests/toolstub/mach/mach.h - NOT Apple's header (tests/toolstub/README) */
#ifndef RTBM_TOOLSTUB_MACH_H
#define RTBM_TOOLSTUB_MACH_H
#include <stdint.h>
typedef int kern_return_t;
typedef unsigned int mach_port_t;
typedef mach_port_t task_port_t;
typedef unsigned int natural_t;
typedef int boolean_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
#define KERN_SUCCESS 0
mach_port_t mach_task_self(void);
/* Darwin's <time.h> gives these; Linux's does not */
#include <time.h>
#define CLOCK_UPTIME_RAW 8
uint64_t clock_gettime_nsec_np(clockid_t clock_id);
#endif
