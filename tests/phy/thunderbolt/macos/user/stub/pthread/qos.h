/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* macos/tests/stub/pthread/qos.h - NOT Apple's header (macos/tests/stub/README) */
#ifndef KEXT_STUB_QOS_H
#define KEXT_STUB_QOS_H
#include <pthread.h>
#include <mach/mach.h>
typedef unsigned int qos_class_t;
#define QOS_CLASS_UNSPECIFIED 0x00
#define QOS_CLASS_DEFAULT 0x15
#define QOS_CLASS_USER_INTERACTIVE 0x21
int pthread_get_qos_class_np(pthread_t thread, qos_class_t *qos, int *rel);
int pthread_set_qos_class_self_np(qos_class_t qos, int rel);
mach_port_t pthread_mach_thread_np(pthread_t thread);
#endif
