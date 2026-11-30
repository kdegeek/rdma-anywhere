/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
/*
 * AppleTBFamily.h - this project's own declarations of the part of the
 * system's Thunderbolt family (IOThunderboltFamily) that the kernel
 * extension in this directory calls.
 *
 * What it is. macOS publishes no header for this family. A third-party
 * kernel extension that has to work with it can only bind to the functions
 * the family exports. This file names those functions, with the argument
 * lists the extension relies on, for interoperability with the system and
 * for nothing else. It was written by this project and contains no text of
 * the system vendor's: no header, source or documentation of theirs was
 * copied. What the arguments mean was established by studying how the
 * system's own drivers use these functions, as far as interoperability
 * required. The only strings of theirs are the exported symbol names that
 * a binding has to spell, and the class names inside them.
 *
 * How it binds. Each function is declared with the family's exported symbol
 * as its assembler name and takes the object as its first argument. Nothing
 * goes through the family's virtual tables and no field of its objects is
 * read. The objects passed are made by the family's own constructors
 * declared here, are exactly of the class whose symbol is called, and are
 * released as the OSObjects they are (tb_release). The comment above a
 * declaration gives the method its symbol stands for.
 *
 * What may break. This interface is private to the system and unversioned:
 * it may change with any system version, without notice. If an exported
 * name disappears, the system refuses to load the extension, which is the
 * safe failure. If a function keeps its name and changes its meaning, its
 * arguments, or the layout of the completion structure below, nothing can
 * detect it and the result may be a kernel panic. So an extension that
 * uses this file has to name the family version it was built against in
 * its property list, check the system's version when it starts, and be
 * built and tried again on every system version before it is trusted
 * there. (The prototype beside this file makes no such check.)
 *
 * Exercised on: macOS 26.3 (build 25D125) on Apple M1, with
 * IOThunderboltFamily 9.3.3. Nowhere else.
 */
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMapper.h>
#include <ptrauth.h>

class IOThunderboltController;     /* opaque; an IOService in the registry */
class IOThunderboltPort;           /* opaque; an IOService in the registry */
class IOThunderboltTransmitQueue;
class IOThunderboltReceiveQueue;
class IOThunderboltPath;
class IOThunderboltAbstractPath;   /* base of IOThunderboltPath; same object address (single inheritance) */
class IOThunderboltSwitch;         /* opaque; the host router */
class IOMapper;
class IOThunderboltTransmitCommand;
class IOThunderboltReceiveCommand;

/* IOThunderboltHopIDRange: 32 bits passed by value, the first hop of the
 * range in bits 0-15 and the last in bits 16-31. */
static inline uint32_t tb_hop_range(uint16_t start, uint16_t end) { return (uint32_t)start | ((uint32_t)end << 16); }

/* Completion of transmit and receive commands: {target, action, parameter},
 * 24 bytes, passed by value (hence by reference in the AArch64 ABI). The
 * action is a pointer signed with key IA and the constant discriminator
 * TB_COMPLETION_DISC; tb_make_completion() builds the structure. The family
 * calls action(target, parameter, status, command), four arguments, once per
 * submitted command, on the work loop the command's queue was made with. A
 * command still outstanding when its queue is stopped completes with an
 * aborted status. */
typedef void (*tb_tx_action_t)(void *target, void *parameter, int status, IOThunderboltTransmitCommand *cmd);
typedef void (*tb_rx_action_t)(void *target, void *parameter, int status, IOThunderboltReceiveCommand *cmd);
struct tb_completion { void *target; void *action; void *parameter; };
#define TB_COMPLETION_DISC 0xA0D8
static inline tb_completion tb_make_completion(void *target, void *fn, void *param)
{
	tb_completion c = { target, ptrauth_sign_unauthenticated(ptrauth_strip(fn, ptrauth_key_asia), ptrauth_key_asia, TB_COMPLETION_DISC), param };
	return c;
}

/* All these objects are OSObjects with single inheritance: the object pointer
 * is the OSObject pointer, and retain/release go through OSObject's public
 * vtable. */
static inline void tb_release(void *o) { if (o) ((OSObject *)o)->release(); }

extern "C" {

/* IOThunderboltTransmitQueue::withControllerAndWorkLoop(IOThunderboltController*, IOWorkLoop*) */
IOThunderboltTransmitQueue * tb_TransmitQueue_withControllerAndWorkLoop(IOThunderboltController* a0, IOWorkLoop* a1) __asm__("__ZN26IOThunderboltTransmitQueue25withControllerAndWorkLoopEP23IOThunderboltControllerP10IOWorkLoop");
/* IOThunderboltTransmitQueue::enableRawMode(bool) */
IOReturn tb_TransmitQueue_enableRawMode(IOThunderboltTransmitQueue *self, bool a0) __asm__("__ZN26IOThunderboltTransmitQueue13enableRawModeEb");
/* IOThunderboltTransmitQueue::setFlags(unsigned int) */
IOReturn tb_TransmitQueue_setFlags(IOThunderboltTransmitQueue *self, uint32_t a0) __asm__("__ZN26IOThunderboltTransmitQueue8setFlagsEj");
/* IOThunderboltTransmitQueue::setQueueType(unsigned short) */
IOReturn tb_TransmitQueue_setQueueType(IOThunderboltTransmitQueue *self, uint16_t a0) __asm__("__ZN26IOThunderboltTransmitQueue12setQueueTypeEt");
/* IOThunderboltTransmitQueue::setRingSize(unsigned int) */
IOReturn tb_TransmitQueue_setRingSize(IOThunderboltTransmitQueue *self, uint32_t a0) __asm__("__ZN26IOThunderboltTransmitQueue11setRingSizeEj");
/* IOThunderboltTransmitQueue::setMaxFrameSize(unsigned long long) */
IOReturn tb_TransmitQueue_setMaxFrameSize(IOThunderboltTransmitQueue *self, uint64_t a0) __asm__("__ZN26IOThunderboltTransmitQueue15setMaxFrameSizeEy");
/* IOThunderboltTransmitQueue::enableE2EFlowControl(bool) */
IOReturn tb_TransmitQueue_enableE2EFlowControl(IOThunderboltTransmitQueue *self, bool a0) __asm__("__ZN26IOThunderboltTransmitQueue20enableE2EFlowControlEb");
/* IOThunderboltTransmitQueue::allocate() */
IOReturn tb_TransmitQueue_allocate(IOThunderboltTransmitQueue *self) __asm__("__ZN26IOThunderboltTransmitQueue8allocateEv");
/* IOThunderboltTransmitQueue::deallocate() */
IOReturn tb_TransmitQueue_deallocate(IOThunderboltTransmitQueue *self) __asm__("__ZN26IOThunderboltTransmitQueue10deallocateEv");
/* IOThunderboltTransmitQueue::getHopID(unsigned short*) */
IOReturn tb_TransmitQueue_getHopID(IOThunderboltTransmitQueue *self, uint16_t * a0) __asm__("__ZN26IOThunderboltTransmitQueue8getHopIDEPt");
/* IOThunderboltTransmitQueue::start() */
IOReturn tb_TransmitQueue_start(IOThunderboltTransmitQueue *self) __asm__("__ZN26IOThunderboltTransmitQueue5startEv");
/* IOThunderboltTransmitQueue::stop() */
IOReturn tb_TransmitQueue_stop(IOThunderboltTransmitQueue *self) __asm__("__ZN26IOThunderboltTransmitQueue4stopEv");
/* IOThunderboltTransmitQueue::submit(IOThunderboltTransmitCommand*) */
IOReturn tb_TransmitQueue_submit(IOThunderboltTransmitQueue *self, IOThunderboltTransmitCommand* a0) __asm__("__ZN26IOThunderboltTransmitQueue6submitEP28IOThunderboltTransmitCommand");
/* IOThunderboltTransmitQueue::copyDescriptorMemory() */
IOMemoryDescriptor * tb_TransmitQueue_copyDescriptorMemory(IOThunderboltTransmitQueue *self) __asm__("__ZN26IOThunderboltTransmitQueue20copyDescriptorMemoryEv");
/* IOThunderboltTransmitQueue::copyDeviceMemory() */
IOMemoryDescriptor * tb_TransmitQueue_copyDeviceMemory(IOThunderboltTransmitQueue *self) __asm__("__ZN26IOThunderboltTransmitQueue16copyDeviceMemoryEv");
/* IOThunderboltReceiveQueue::withControllerAndWorkLoop(IOThunderboltController*, IOWorkLoop*) */
IOThunderboltReceiveQueue * tb_ReceiveQueue_withControllerAndWorkLoop(IOThunderboltController* a0, IOWorkLoop* a1) __asm__("__ZN25IOThunderboltReceiveQueue25withControllerAndWorkLoopEP23IOThunderboltControllerP10IOWorkLoop");
/* IOThunderboltReceiveQueue::enableRawMode(bool) */
IOReturn tb_ReceiveQueue_enableRawMode(IOThunderboltReceiveQueue *self, bool a0) __asm__("__ZN25IOThunderboltReceiveQueue13enableRawModeEb");
/* IOThunderboltReceiveQueue::setFlags(unsigned int) */
IOReturn tb_ReceiveQueue_setFlags(IOThunderboltReceiveQueue *self, uint32_t a0) __asm__("__ZN25IOThunderboltReceiveQueue8setFlagsEj");
/* IOThunderboltReceiveQueue::setSOFPDFBitmask(unsigned short) */
IOReturn tb_ReceiveQueue_setSOFPDFBitmask(IOThunderboltReceiveQueue *self, uint16_t a0) __asm__("__ZN25IOThunderboltReceiveQueue16setSOFPDFBitmaskEt");
/* IOThunderboltReceiveQueue::setEOFPDFBitmask(unsigned short) */
IOReturn tb_ReceiveQueue_setEOFPDFBitmask(IOThunderboltReceiveQueue *self, uint16_t a0) __asm__("__ZN25IOThunderboltReceiveQueue16setEOFPDFBitmaskEt");
/* IOThunderboltReceiveQueue::setQueueType(unsigned short) */
IOReturn tb_ReceiveQueue_setQueueType(IOThunderboltReceiveQueue *self, uint16_t a0) __asm__("__ZN25IOThunderboltReceiveQueue12setQueueTypeEt");
/* IOThunderboltReceiveQueue::setRingSize(unsigned int) */
IOReturn tb_ReceiveQueue_setRingSize(IOThunderboltReceiveQueue *self, uint32_t a0) __asm__("__ZN25IOThunderboltReceiveQueue11setRingSizeEj");
/* IOThunderboltReceiveQueue::setMaxFrameSize(unsigned long long) */
IOReturn tb_ReceiveQueue_setMaxFrameSize(IOThunderboltReceiveQueue *self, uint64_t a0) __asm__("__ZN25IOThunderboltReceiveQueue15setMaxFrameSizeEy");
/* IOThunderboltReceiveQueue::setTxE2EHopID(unsigned short) */
IOReturn tb_ReceiveQueue_setTxE2EHopID(IOThunderboltReceiveQueue *self, uint16_t a0) __asm__("__ZN25IOThunderboltReceiveQueue13setTxE2EHopIDEt");
/* IOThunderboltReceiveQueue::enableE2EFlowControl(bool) */
IOReturn tb_ReceiveQueue_enableE2EFlowControl(IOThunderboltReceiveQueue *self, bool a0) __asm__("__ZN25IOThunderboltReceiveQueue20enableE2EFlowControlEb");
/* IOThunderboltReceiveQueue::allocate() */
IOReturn tb_ReceiveQueue_allocate(IOThunderboltReceiveQueue *self) __asm__("__ZN25IOThunderboltReceiveQueue8allocateEv");
/* IOThunderboltReceiveQueue::deallocate() */
IOReturn tb_ReceiveQueue_deallocate(IOThunderboltReceiveQueue *self) __asm__("__ZN25IOThunderboltReceiveQueue10deallocateEv");
/* IOThunderboltReceiveQueue::getHopID(unsigned short*) */
IOReturn tb_ReceiveQueue_getHopID(IOThunderboltReceiveQueue *self, uint16_t * a0) __asm__("__ZN25IOThunderboltReceiveQueue8getHopIDEPt");
/* IOThunderboltReceiveQueue::start() */
IOReturn tb_ReceiveQueue_start(IOThunderboltReceiveQueue *self) __asm__("__ZN25IOThunderboltReceiveQueue5startEv");
/* IOThunderboltReceiveQueue::stop() */
IOReturn tb_ReceiveQueue_stop(IOThunderboltReceiveQueue *self) __asm__("__ZN25IOThunderboltReceiveQueue4stopEv");
/* IOThunderboltReceiveQueue::submit(IOThunderboltReceiveCommand*) */
IOReturn tb_ReceiveQueue_submit(IOThunderboltReceiveQueue *self, IOThunderboltReceiveCommand* a0) __asm__("__ZN25IOThunderboltReceiveQueue6submitEP27IOThunderboltReceiveCommand");
/* IOThunderboltReceiveQueue::copyDescriptorMemory() */
IOMemoryDescriptor * tb_ReceiveQueue_copyDescriptorMemory(IOThunderboltReceiveQueue *self) __asm__("__ZN25IOThunderboltReceiveQueue20copyDescriptorMemoryEv");
/* IOThunderboltReceiveQueue::copyDeviceMemory() */
IOMemoryDescriptor * tb_ReceiveQueue_copyDeviceMemory(IOThunderboltReceiveQueue *self) __asm__("__ZN25IOThunderboltReceiveQueue16copyDeviceMemoryEv");
/* IOThunderboltPath::withController(IOThunderboltController*) */
IOThunderboltPath * tb_Path_withController(IOThunderboltController* a0) __asm__("__ZN17IOThunderboltPath14withControllerEP23IOThunderboltController");
/* IOThunderboltAbstractPath::setInitialCredits(unsigned int) */
IOReturn tb_AbstractPath_setInitialCredits(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN25IOThunderboltAbstractPath17setInitialCreditsEj");
/* IOThunderboltAbstractPath::setSourceInitialCredits(unsigned int) */
IOReturn tb_AbstractPath_setSourceInitialCredits(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN25IOThunderboltAbstractPath23setSourceInitialCreditsEj");
/* IOThunderboltAbstractPath::setDestinationInitialCredits(unsigned int) */
IOReturn tb_AbstractPath_setDestinationInitialCredits(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN25IOThunderboltAbstractPath28setDestinationInitialCreditsEj");
/* IOThunderboltAbstractPath::setPriority(unsigned int) */
IOReturn tb_AbstractPath_setPriority(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN25IOThunderboltAbstractPath11setPriorityEj");
/* IOThunderboltAbstractPath::setWeight(unsigned int) */
IOReturn tb_AbstractPath_setWeight(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN25IOThunderboltAbstractPath9setWeightEj");
/* IOThunderboltAbstractPath::setCounterEnable(unsigned int) */
IOReturn tb_AbstractPath_setCounterEnable(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN25IOThunderboltAbstractPath16setCounterEnableEj");
/* IOThunderboltAbstractPath::setDropPacketEnable(unsigned int) */
IOReturn tb_AbstractPath_setDropPacketEnable(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN25IOThunderboltAbstractPath19setDropPacketEnableEj");
/* IOThunderboltAbstractPath::setIngressFlowControlEnable(unsigned int) */
IOReturn tb_AbstractPath_setIngressFlowControlEnable(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN25IOThunderboltAbstractPath27setIngressFlowControlEnableEj");
/* IOThunderboltAbstractPath::setEgressFlowControlEnable(unsigned int) */
IOReturn tb_AbstractPath_setEgressFlowControlEnable(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN25IOThunderboltAbstractPath26setEgressFlowControlEnableEj");
/* IOThunderboltAbstractPath::setIngressSharedBufferingEnable(unsigned int) */
IOReturn tb_AbstractPath_setIngressSharedBufferingEnable(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN25IOThunderboltAbstractPath31setIngressSharedBufferingEnableEj");
/* IOThunderboltAbstractPath::setEgressSharedBufferingEnable(unsigned int) */
IOReturn tb_AbstractPath_setEgressSharedBufferingEnable(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN25IOThunderboltAbstractPath30setEgressSharedBufferingEnableEj");
/* IOThunderboltAbstractPath::setNonFlowControlledCredits(unsigned int) */
IOReturn tb_AbstractPath_setNonFlowControlledCredits(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN25IOThunderboltAbstractPath27setNonFlowControlledCreditsEj");
/* IOThunderboltAbstractPath::setFlags(unsigned int) */
IOReturn tb_AbstractPath_setFlags(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN25IOThunderboltAbstractPath8setFlagsEj");
/* IOThunderboltPath::setRoutingOptions(unsigned int) */
IOReturn tb_Path_setRoutingOptions(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN17IOThunderboltPath17setRoutingOptionsEj");
/* IOThunderboltPath::setSourcePort(IOThunderboltPort*) */
IOReturn tb_Path_setSourcePort(IOThunderboltPath *self, IOThunderboltPort* a0) __asm__("__ZN17IOThunderboltPath13setSourcePortEP17IOThunderboltPort");
/* IOThunderboltPath::setDestinationPort(IOThunderboltPort*) */
IOReturn tb_Path_setDestinationPort(IOThunderboltPath *self, IOThunderboltPort* a0) __asm__("__ZN17IOThunderboltPath18setDestinationPortEP17IOThunderboltPort");
/* IOThunderboltPath::setSourceHopIDRange(IOThunderboltHopIDRange) */
IOReturn tb_Path_setSourceHopIDRange(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN17IOThunderboltPath19setSourceHopIDRangeE23IOThunderboltHopIDRange");
/* IOThunderboltPath::setDestinationHopIDRange(IOThunderboltHopIDRange) */
IOReturn tb_Path_setDestinationHopIDRange(IOThunderboltPath *self, uint32_t a0) __asm__("__ZN17IOThunderboltPath24setDestinationHopIDRangeE23IOThunderboltHopIDRange");
/* IOThunderboltPath::allocate() */
IOReturn tb_Path_allocate(IOThunderboltPath *self) __asm__("__ZN17IOThunderboltPath8allocateEv");
/* IOThunderboltPath::deallocate() */
IOReturn tb_Path_deallocate(IOThunderboltPath *self) __asm__("__ZN17IOThunderboltPath10deallocateEv");
/* IOThunderboltPath::getAllocatedSourceHopID() */
uint16_t tb_Path_getAllocatedSourceHopID(IOThunderboltPath *self) __asm__("__ZN17IOThunderboltPath23getAllocatedSourceHopIDEv");
/* IOThunderboltPath::getAllocatedDestinationHopID() */
uint16_t tb_Path_getAllocatedDestinationHopID(IOThunderboltPath *self) __asm__("__ZN17IOThunderboltPath28getAllocatedDestinationHopIDEv");
/* IOThunderboltPath::activateSynchronous() */
IOReturn tb_Path_activateSynchronous(IOThunderboltPath *self) __asm__("__ZN17IOThunderboltPath19activateSynchronousEv");
/* IOThunderboltPath::deactivateSynchronous() */
IOReturn tb_Path_deactivateSynchronous(IOThunderboltPath *self) __asm__("__ZN17IOThunderboltPath21deactivateSynchronousEv");
/* IOThunderboltTransmitCommand::withControllerAndQueue(IOThunderboltController*, IOThunderboltTransmitQueue*) */
IOThunderboltTransmitCommand * tb_TransmitCommand_withControllerAndQueue(IOThunderboltController* a0, IOThunderboltTransmitQueue* a1) __asm__("__ZN28IOThunderboltTransmitCommand22withControllerAndQueueEP23IOThunderboltControllerP26IOThunderboltTransmitQueue");
/* IOThunderboltTransmitCommand::setMemoryDescriptor(IOMemoryDescriptor*) */
IOReturn tb_TransmitCommand_setMemoryDescriptor(IOThunderboltTransmitCommand *self, IOMemoryDescriptor* a0) __asm__("__ZN28IOThunderboltTransmitCommand19setMemoryDescriptorEP18IOMemoryDescriptor");
/* IOThunderboltTransmitCommand::setOffset(unsigned long long) */
IOReturn tb_TransmitCommand_setOffset(IOThunderboltTransmitCommand *self, uint64_t a0) __asm__("__ZN28IOThunderboltTransmitCommand9setOffsetEy");
/* IOThunderboltTransmitCommand::setLength(unsigned long long) */
IOReturn tb_TransmitCommand_setLength(IOThunderboltTransmitCommand *self, uint64_t a0) __asm__("__ZN28IOThunderboltTransmitCommand9setLengthEy");
/* IOThunderboltTransmitCommand::setSOF(unsigned char) */
IOReturn tb_TransmitCommand_setSOF(IOThunderboltTransmitCommand *self, uint8_t a0) __asm__("__ZN28IOThunderboltTransmitCommand6setSOFEh");
/* IOThunderboltTransmitCommand::setEOF(unsigned char) */
IOReturn tb_TransmitCommand_setEOF(IOThunderboltTransmitCommand *self, uint8_t a0) __asm__("__ZN28IOThunderboltTransmitCommand6setEOFEh");
/* IOThunderboltTransmitCommand::setCompletion(IOThunderboltTransmitCommand::Completion) */
IOReturn tb_TransmitCommand_setCompletion(IOThunderboltTransmitCommand *self, tb_completion a0) __asm__("__ZN28IOThunderboltTransmitCommand13setCompletionENS_10CompletionE");
/* IOThunderboltTransmitCommand::setInterruptMode(unsigned int) */
IOReturn tb_TransmitCommand_setInterruptMode(IOThunderboltTransmitCommand *self, uint32_t a0) __asm__("__ZN28IOThunderboltTransmitCommand16setInterruptModeEj");
/* IOThunderboltTransmitCommand::setProducerIndexUpdateMode(unsigned int) */
IOReturn tb_TransmitCommand_setProducerIndexUpdateMode(IOThunderboltTransmitCommand *self, uint32_t a0) __asm__("__ZN28IOThunderboltTransmitCommand26setProducerIndexUpdateModeEj");
/* IOThunderboltReceiveCommand::withControllerAndQueue(IOThunderboltController*, IOThunderboltReceiveQueue*) */
IOThunderboltReceiveCommand * tb_ReceiveCommand_withControllerAndQueue(IOThunderboltController* a0, IOThunderboltReceiveQueue* a1) __asm__("__ZN27IOThunderboltReceiveCommand22withControllerAndQueueEP23IOThunderboltControllerP25IOThunderboltReceiveQueue");
/* IOThunderboltReceiveCommand::setMemoryDescriptor(IOMemoryDescriptor*) */
IOReturn tb_ReceiveCommand_setMemoryDescriptor(IOThunderboltReceiveCommand *self, IOMemoryDescriptor* a0) __asm__("__ZN27IOThunderboltReceiveCommand19setMemoryDescriptorEP18IOMemoryDescriptor");
/* IOThunderboltReceiveCommand::setOffset(unsigned long long) */
IOReturn tb_ReceiveCommand_setOffset(IOThunderboltReceiveCommand *self, uint64_t a0) __asm__("__ZN27IOThunderboltReceiveCommand9setOffsetEy");
/* IOThunderboltReceiveCommand::setLength(unsigned long long) */
IOReturn tb_ReceiveCommand_setLength(IOThunderboltReceiveCommand *self, uint64_t a0) __asm__("__ZN27IOThunderboltReceiveCommand9setLengthEy");
/* IOThunderboltReceiveCommand::setCompletion(IOThunderboltReceiveCommand::Completion) */
IOReturn tb_ReceiveCommand_setCompletion(IOThunderboltReceiveCommand *self, tb_completion a0) __asm__("__ZN27IOThunderboltReceiveCommand13setCompletionENS_10CompletionE");
/* IOThunderboltReceiveCommand::getReceivedLength() */
uint64_t tb_ReceiveCommand_getReceivedLength(IOThunderboltReceiveCommand *self) __asm__("__ZN27IOThunderboltReceiveCommand17getReceivedLengthEv");
/* IOThunderboltReceiveCommand::setConsumerIndexUpdateMode(unsigned int) */
IOReturn tb_ReceiveCommand_setConsumerIndexUpdateMode(IOThunderboltReceiveCommand *self, uint32_t a0) __asm__("__ZN27IOThunderboltReceiveCommand26setConsumerIndexUpdateModeEj");
/* IOThunderboltReceiveCommand::setInterruptMode(unsigned int) */
IOReturn tb_ReceiveCommand_setInterruptMode(IOThunderboltReceiveCommand *self, uint32_t a0) __asm__("__ZN27IOThunderboltReceiveCommand16setInterruptModeEj");

/* ---- the controller's mapper, index updates and polls, a received frame's marks, a path's state ---- */
/* IOThunderboltTransmitQueue::copyMapper() const : IOMapper*, retained; only after allocate() */
IOMapper * tb_TransmitQueue_copyMapper(IOThunderboltTransmitQueue *self) __asm__("__ZNK26IOThunderboltTransmitQueue10copyMapperEv");
/* IOThunderboltReceiveQueue::copyMapper() const */
IOMapper * tb_ReceiveQueue_copyMapper(IOThunderboltReceiveQueue *self) __asm__("__ZNK25IOThunderboltReceiveQueue10copyMapperEv");
/* IOThunderboltTransmitQueue::updateProducerIndex() */
IOReturn tb_TransmitQueue_updateProducerIndex(IOThunderboltTransmitQueue *self) __asm__("__ZN26IOThunderboltTransmitQueue19updateProducerIndexEv");
/* IOThunderboltReceiveQueue::updateConsumerIndex() */
IOReturn tb_ReceiveQueue_updateConsumerIndex(IOThunderboltReceiveQueue *self) __asm__("__ZN25IOThunderboltReceiveQueue19updateConsumerIndexEv");
/* IOThunderboltTransmitQueue::checkNHIForData() : completions run inside the call */
IOReturn tb_TransmitQueue_checkNHIForData(IOThunderboltTransmitQueue *self) __asm__("__ZN26IOThunderboltTransmitQueue15checkNHIForDataEv");
/* IOThunderboltReceiveQueue::checkNHIForData() */
IOReturn tb_ReceiveQueue_checkNHIForData(IOThunderboltReceiveQueue *self) __asm__("__ZN25IOThunderboltReceiveQueue15checkNHIForDataEv");
/* IOThunderboltReceiveCommand::getEOF() / getSOF() : PDF code of the received frame, valid in the completion */
uint8_t tb_ReceiveCommand_getEOF(IOThunderboltReceiveCommand *self) __asm__("__ZN27IOThunderboltReceiveCommand6getEOFEv");
uint8_t tb_ReceiveCommand_getSOF(IOThunderboltReceiveCommand *self) __asm__("__ZN27IOThunderboltReceiveCommand6getSOFEv");
/* IOThunderboltPath::getState() : 2 = active */
uint32_t tb_Path_getState(IOThunderboltPath *self) __asm__("__ZN17IOThunderboltPath8getStateEv");

/* ---- the router's configuration spaces and its ports ----
 * Synchronous config space access on the controller. space: 0 path/hops, 1 adapter,
 * 2 router, 3 counters. Takes the controller gate itself and sleeps: call from an
 * ordinary thread, never from a completion or with the gate held. */
IOReturn tb_Controller_configReadDWord(IOThunderboltController *self, uint64_t route, uint32_t port, uint32_t space, uint32_t offset, uint32_t *out) __asm__("__ZN23IOThunderboltController15configReadDWordEyjjjPj");
IOReturn tb_Controller_configWriteDWord(IOThunderboltController *self, uint64_t route, uint32_t port, uint32_t space, uint32_t offset, uint32_t data) __asm__("__ZN23IOThunderboltController16configWriteDWordEyjjjj");
/* IOThunderboltSwitch::portAtIndex(int adapterNumber, bool createIfAbsent): the existing port, not retained, NULL if absent */
IOThunderboltPort * tb_Switch_portAtIndex(IOThunderboltSwitch *self, int index, bool create) __asm__("__ZN19IOThunderboltSwitch11portAtIndexEib");
uint32_t tb_Switch_getMaxPortNumber(IOThunderboltSwitch *self) __asm__("__ZN19IOThunderboltSwitch16getMaxPortNumberEv");
uint32_t tb_Port_getPortNumber(IOThunderboltPort *self) __asm__("__ZN17IOThunderboltPort13getPortNumberEv");
uint32_t tb_Port_getAdapterType(IOThunderboltPort *self) __asm__("__ZN17IOThunderboltPort14getAdapterTypeEv");
uint32_t tb_Port_getPortState(IOThunderboltPort *self) __asm__("__ZN17IOThunderboltPort12getPortStateEv");
/* getMaxInHopID / getMaxOutHopID take the controller gate: call off-gate */
uint16_t tb_Port_getMaxInHopID(IOThunderboltPort *self) __asm__("__ZN17IOThunderboltPort13getMaxInHopIDEv");
uint16_t tb_Port_getMaxOutHopID(IOThunderboltPort *self) __asm__("__ZN17IOThunderboltPort14getMaxOutHopIDEv");


}
