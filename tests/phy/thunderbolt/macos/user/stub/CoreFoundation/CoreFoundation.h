/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* macos/tests/stub/CoreFoundation/CoreFoundation.h - NOT Apple's header (macos/tests/stub/README) */
#ifndef KEXT_STUB_CF_H
#define KEXT_STUB_CF_H
#include <stdbool.h>
#include <stdint.h>
typedef const void *CFTypeRef;
typedef unsigned long CFTypeID;
typedef long CFIndex;
typedef uint32_t CFStringEncoding;
typedef const struct kext_stub_alloc *CFAllocatorRef;
typedef const struct kext_stub_string *CFStringRef;
typedef const struct kext_stub_dict *CFDictionaryRef;
typedef struct kext_stub_dict *CFMutableDictionaryRef;
#define kCFStringEncodingASCII 0x0600u
extern const CFAllocatorRef kCFAllocatorDefault;
void CFRelease(CFTypeRef cf);
CFTypeID CFGetTypeID(CFTypeRef cf);
CFTypeID CFStringGetTypeID(void);
bool CFStringGetCString(CFStringRef s, char *buffer, CFIndex size, CFStringEncoding encoding);
CFStringRef kext_stub_cfstr(const char *s);
#define CFSTR(s) kext_stub_cfstr(s)
#endif
