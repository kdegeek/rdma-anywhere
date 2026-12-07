/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* macos/tests/stub/mach/thread_act.h - NOT Apple's header (macos/tests/stub/README) */
#ifndef KEXT_STUB_THREAD_ACT_H
#define KEXT_STUB_THREAD_ACT_H
#include <mach/mach.h>
#include <mach/thread_policy.h>
typedef mach_port_t thread_act_t;
kern_return_t thread_policy_set(thread_act_t thread, uint32_t flavor, thread_policy_t policy_info, natural_t count);
#endif
