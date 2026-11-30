/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/* tests/toolstub/IOKit/IOKitLib.h - NOT Apple's header (tests/toolstub/README) */
#ifndef RTBM_TOOLSTUB_IOKITLIB_H
#define RTBM_TOOLSTUB_IOKITLIB_H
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
typedef struct rtbm_toolstub_notify *IONotificationPortRef;
typedef void (*IOServiceInterestCallback)(void *refcon, io_service_t service, uint32_t messageType, void *messageArgument);

#define rtbm_iokit_err(x)        ((IOReturn)(0xe0000000u | (x)))
#define kIOReturnSuccess         KERN_SUCCESS
#define kIOReturnError           rtbm_iokit_err(0x2bc)
#define kIOReturnNoMemory        rtbm_iokit_err(0x2bd)
#define kIOReturnNoResources     rtbm_iokit_err(0x2be)
#define kIOReturnNoDevice        rtbm_iokit_err(0x2c0)
#define kIOReturnNotPrivileged   rtbm_iokit_err(0x2c1)
#define kIOReturnBadArgument     rtbm_iokit_err(0x2c2)
#define kIOReturnExclusiveAccess rtbm_iokit_err(0x2c5)
#define kIOReturnUnsupported     rtbm_iokit_err(0x2c7)
#define kIOReturnIOError         rtbm_iokit_err(0x2ca)
#define kIOReturnBusy            rtbm_iokit_err(0x2d5)
#define kIOReturnTimeout         rtbm_iokit_err(0x2d6)
#define kIOReturnOffline         rtbm_iokit_err(0x2d7)
#define kIOReturnNotReady        rtbm_iokit_err(0x2d8)
#define kIOReturnNotAttached     rtbm_iokit_err(0x2d9)
#define kIOReturnNoSpace         rtbm_iokit_err(0x2db)
#define kIOReturnNotPermitted    rtbm_iokit_err(0x2e2)
#define kIOReturnUnderrun        rtbm_iokit_err(0x2e7)
#define kIOReturnOverrun         rtbm_iokit_err(0x2e8)
#define kIOReturnAborted         rtbm_iokit_err(0x2eb)
#define kIOReturnNotResponding   rtbm_iokit_err(0x2ed)
#define kIOReturnNotFound        rtbm_iokit_err(0x2f0)

#define kIOServicePlane          "IOService"
#define kIOGeneralInterest       "IOGeneralInterest"
#define kIOMapAnywhere           0x00000001u
#define kIOMapReadOnly           0x00001000u
extern const mach_port_t kIOMainPortDefault;

kern_return_t IOObjectRelease(io_object_t object);
kern_return_t IOObjectRetain(io_object_t object);
boolean_t IOObjectConformsTo(io_object_t object, const io_name_t className);
io_object_t IOIteratorNext(io_iterator_t iterator);
CFMutableDictionaryRef IOServiceMatching(const char *name);
kern_return_t IOServiceGetMatchingServices(mach_port_t mainPort, CFDictionaryRef matching, io_iterator_t *existing);
kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
kern_return_t IOServiceClose(io_connect_t connect);
kern_return_t IORegistryEntryGetParentEntry(io_registry_entry_t entry, const io_name_t plane, io_registry_entry_t *parent);
kern_return_t IORegistryEntryGetChildIterator(io_registry_entry_t entry, const io_name_t plane, io_iterator_t *iterator);
kern_return_t IORegistryEntryGetRegistryEntryID(io_registry_entry_t entry, uint64_t *entryID);
CFTypeRef IORegistryEntryCreateCFProperty(io_registry_entry_t entry, CFStringRef key, CFAllocatorRef allocator,
					  IOOptionBits options);
kern_return_t IOConnectCallMethod(mach_port_t connection, uint32_t selector, const uint64_t *input, uint32_t inputCnt,
				  const void *inputStruct, size_t inputStructCnt, uint64_t *output, uint32_t *outputCnt,
				  void *outputStruct, size_t *outputStructCnt);
kern_return_t IOConnectCallScalarMethod(mach_port_t connection, uint32_t selector, const uint64_t *input,
					uint32_t inputCnt, uint64_t *output, uint32_t *outputCnt);
kern_return_t IOConnectCallStructMethod(mach_port_t connection, uint32_t selector, const void *inputStruct,
					size_t inputStructCnt, void *outputStruct, size_t *outputStructCnt);
kern_return_t IOConnectMapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t intoTask,
				   mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, IOOptionBits options);
kern_return_t IOConnectUnmapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t fromTask,
				     mach_vm_address_t atAddress);
IONotificationPortRef IONotificationPortCreate(mach_port_t mainPort);
void IONotificationPortDestroy(IONotificationPortRef notify);
void IONotificationPortSetDispatchQueue(IONotificationPortRef notify, dispatch_queue_t queue);
kern_return_t IOServiceAddInterestNotification(IONotificationPortRef notifyPort, io_service_t service,
					       const io_name_t interestType, IOServiceInterestCallback callback,
					       void *refCon, io_object_t *notification);
#endif
