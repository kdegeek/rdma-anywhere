/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* tests/toolstub/CoreFoundation/CoreFoundation.h - NOT Apple's header (tests/toolstub/README) */
#ifndef RTBM_TOOLSTUB_CF_H
#define RTBM_TOOLSTUB_CF_H
#include <stdbool.h>
#include <stdint.h>
typedef const void *CFTypeRef;
typedef unsigned long CFTypeID;
typedef long CFIndex;
typedef uint32_t CFStringEncoding;
typedef const struct rtbm_toolstub_alloc *CFAllocatorRef;
typedef const struct rtbm_toolstub_string *CFStringRef;
typedef const struct rtbm_toolstub_number *CFNumberRef;
typedef const struct rtbm_toolstub_boolean *CFBooleanRef;
typedef const struct rtbm_toolstub_dict *CFDictionaryRef;
typedef struct rtbm_toolstub_dict *CFMutableDictionaryRef;
typedef CFIndex CFNumberType;
#define kCFNumberSInt64Type 4
#define kCFStringEncodingUTF8 0x08000100u
extern const CFAllocatorRef kCFAllocatorDefault;
void CFRelease(CFTypeRef cf);
CFTypeID CFGetTypeID(CFTypeRef cf);
CFTypeID CFStringGetTypeID(void);
CFTypeID CFNumberGetTypeID(void);
CFTypeID CFBooleanGetTypeID(void);
bool CFStringGetCString(CFStringRef s, char *buffer, CFIndex size, CFStringEncoding encoding);
CFStringRef CFStringCreateWithCString(CFAllocatorRef alloc, const char *cstr, CFStringEncoding encoding);
bool CFNumberGetValue(CFNumberRef number, CFNumberType type, void *valuePtr);
bool CFBooleanGetValue(CFBooleanRef boolean);
#endif
