/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* tests/toolstub/mach-o/dyld.h - NOT Apple's header (tests/toolstub/README) */
#ifndef RTBM_TOOLSTUB_DYLD_H
#define RTBM_TOOLSTUB_DYLD_H
#include <stdint.h>
int _NSGetExecutablePath(char *buf, uint32_t *bufsize);
#endif
