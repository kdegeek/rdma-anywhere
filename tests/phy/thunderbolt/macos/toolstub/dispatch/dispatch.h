/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* tests/toolstub/dispatch/dispatch.h - NOT Apple's header (tests/toolstub/README) */
#ifndef RTBM_TOOLSTUB_DISPATCH_H
#define RTBM_TOOLSTUB_DISPATCH_H
#include <stdint.h>
typedef struct rtbm_toolstub_queue *dispatch_queue_t;
#define QOS_CLASS_USER_INTERACTIVE 0x21
dispatch_queue_t dispatch_get_global_queue(intptr_t identifier, uintptr_t flags);
#endif
