/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* macos/tests/stub/IOKit/IOKitLib.h - NOT Apple's header (macos/tests/stub/README) */
#ifndef KEXT_STUB_IOKITLIB_H
#define KEXT_STUB_IOKITLIB_H
#include <stddef.h>
#include <stdint.h>
#include <mach/mach.h>
#include <dispatch/dispatch.h>
#include <CoreFoundation/CoreFoundation.h>

typedef kern_return_t IOReturn;
typedef uint32_t IOOptionBits;
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t, io_connect_t, io_iterator_t, io_registry_entry_t;
typedef char io_name_t[128];
typedef struct kext_stub_notify *IONotificationPortRef;
typedef void (*IOServiceInterestCallback)(void *refcon, io_service_t service, natural_t messageType, void *messageArgument);

#define kext_stub_iokit_err(x)   ((IOReturn)(0xe0000000u | (x)))
#define kIOReturnSuccess         KERN_SUCCESS
#define kIOReturnError           kext_stub_iokit_err(0x2bc)
#define kIOReturnNoMemory        kext_stub_iokit_err(0x2bd)
#define kIOReturnNoResources     kext_stub_iokit_err(0x2be)
#define kIOReturnNoDevice        kext_stub_iokit_err(0x2c0)
#define kIOReturnNotPrivileged   kext_stub_iokit_err(0x2c1)
#define kIOReturnBadArgument     kext_stub_iokit_err(0x2c2)
#define kIOReturnExclusiveAccess kext_stub_iokit_err(0x2c5)
#define kIOReturnUnsupported     kext_stub_iokit_err(0x2c7)
#define kIOReturnIOError         kext_stub_iokit_err(0x2ca)
#define kIOReturnBusy            kext_stub_iokit_err(0x2d5)
#define kIOReturnOffline         kext_stub_iokit_err(0x2d7)
#define kIOReturnNotReady        kext_stub_iokit_err(0x2d8)
#define kIOReturnNotAttached     kext_stub_iokit_err(0x2d9)
#define kIOReturnNoSpace         kext_stub_iokit_err(0x2db)
#define kIOReturnNotPermitted    kext_stub_iokit_err(0x2e2)
#define kIOReturnNotResponding   kext_stub_iokit_err(0x2ed)
#define kIOReturnNotFound        kext_stub_iokit_err(0x2f0)

#define kIOServicePlane          "IOService"
#define kIOGeneralInterest       "IOGeneralInterest"
extern const mach_port_t kIOMainPortDefault;

/* the plane and class names as plain strings: the SDK's io_name_t parameters, which a string literal shorter than 128
 * bytes satisfies there, would make a compiler here warn of an over-read */
kern_return_t IOObjectRelease(io_object_t object);
kern_return_t IOObjectRetain(io_object_t object);
boolean_t IOObjectConformsTo(io_object_t object, const char *className);
io_object_t IOIteratorNext(io_iterator_t iterator);
CFMutableDictionaryRef IOServiceMatching(const char *name);
kern_return_t IOServiceGetMatchingServices(mach_port_t mainPort, CFDictionaryRef matching, io_iterator_t *existing);
kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
kern_return_t IOServiceClose(io_connect_t connect);
kern_return_t IORegistryEntryGetParentEntry(io_registry_entry_t entry, const char *plane, io_registry_entry_t *parent);
kern_return_t IORegistryEntryGetChildIterator(io_registry_entry_t entry, const char *plane, io_iterator_t *iterator);
CFTypeRef IORegistryEntryCreateCFProperty(io_registry_entry_t entry, CFStringRef key, CFAllocatorRef allocator,
					  IOOptionBits options);
kern_return_t IOConnectCallMethod(mach_port_t connection, uint32_t selector, const uint64_t *input, uint32_t inputCnt,
				  const void *inputStruct, size_t inputStructCnt, uint64_t *output, uint32_t *outputCnt,
				  void *outputStruct, size_t *outputStructCnt);
kern_return_t IOConnectCallScalarMethod(mach_port_t connection, uint32_t selector, const uint64_t *input,
					uint32_t inputCnt, uint64_t *output, uint32_t *outputCnt);
kern_return_t IOConnectCallStructMethod(mach_port_t connection, uint32_t selector, const void *inputStruct,
					size_t inputStructCnt, void *outputStruct, size_t *outputStructCnt);
IONotificationPortRef IONotificationPortCreate(mach_port_t mainPort);
void IONotificationPortDestroy(IONotificationPortRef notify);
void IONotificationPortSetDispatchQueue(IONotificationPortRef notify, dispatch_queue_t queue);
kern_return_t IOServiceAddInterestNotification(IONotificationPortRef notifyPort, io_service_t service,
					       const char *interestType, IOServiceInterestCallback callback,
					       void *refCon, io_object_t *notification);
#endif
