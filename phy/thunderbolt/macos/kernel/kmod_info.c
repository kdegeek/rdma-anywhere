/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * kmod_info.c - module information of the rdmany_tb kernel extension: its
 * bundle identifier and version (Info.plist's CFBundleVersion, the version
 * the system compares; it stamps that one over this at load), and its start
 * and stop routines
 * (rdmany_tb.cpp), which make the link core's shim ready before any service
 * starts and undo it after the last one stopped.
 */
#include <mach/mach_types.h>
#include <mach/kmod.h>

extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);
extern kern_return_t rdmany_tb_module_start(kmod_info_t *ki, void *data);
extern kern_return_t rdmany_tb_module_stop(kmod_info_t *ki, void *data);

__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(ai.maurienne.rdma-anywhere.tb, "0.4.5", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = rdmany_tb_module_start;
__private_extern__ kmod_stop_func_t *_antimain = rdmany_tb_module_stop;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
