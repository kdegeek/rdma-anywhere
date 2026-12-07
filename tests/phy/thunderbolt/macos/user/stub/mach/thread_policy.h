/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* macos/tests/stub/mach/thread_policy.h - NOT Apple's header (macos/tests/stub/README) */
#ifndef KEXT_STUB_THREAD_POLICY_H
#define KEXT_STUB_THREAD_POLICY_H
#include <stdint.h>
typedef int *thread_policy_t;
typedef struct { uint32_t period, computation, constraint; int preemptible; } thread_time_constraint_policy_data_t;
typedef struct { uint32_t no_data; } thread_standard_policy_data_t;
#define THREAD_STANDARD_POLICY 1
#define THREAD_STANDARD_POLICY_COUNT 0
#define THREAD_TIME_CONSTRAINT_POLICY 2
#define THREAD_TIME_CONSTRAINT_POLICY_COUNT 4
#endif
