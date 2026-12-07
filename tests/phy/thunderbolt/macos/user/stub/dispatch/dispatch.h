/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* macos/tests/stub/dispatch/dispatch.h - NOT Apple's header (macos/tests/stub/README) */
#ifndef KEXT_STUB_DISPATCH_H
#define KEXT_STUB_DISPATCH_H
#include <stdint.h>
#include <pthread/qos.h>
typedef struct kext_stub_queue *dispatch_queue_t;
dispatch_queue_t dispatch_get_global_queue(intptr_t identifier, uintptr_t flags);
#endif
