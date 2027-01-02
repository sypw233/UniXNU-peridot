// SPDX-License-Identifier: BSD-2-Clause-Patent
// Jump thunks into stock prelinked com.apple.iokit.IOAudio2Family (iOS 27.0.1 24A446).
// Each target is vm_kernel_slide + unslid kernelcache VM address.
.macro IOA2_THUNK name, lo0, lo16, lo32, lo48
.p2align 2
.globl \name
\name:
    bti c
    adrp x16, _vm_kernel_slide@PAGE
    ldr x16, [x16, _vm_kernel_slide@PAGEOFF]
    movz x17, #\lo0
    movk x17, #\lo16, lsl #16
    movk x17, #\lo32, lsl #32
    movk x17, #\lo48, lsl #48
    add x16, x16, x17
    br x16
.endm

.text
// Constructor / Destructor
// IOAudio2Device::IOAudio2Device(const OSMetaClass *) @ 0xfffffff009f83230
IOA2_THUNK __ZN14IOAudio2DeviceC2EPK11OSMetaClass, 0x3230, 0x09f8, 0xfff0, 0xffff
// IOAudio2Device::~IOAudio2Device() (D2) @ 0xfffffff009f832a0
IOA2_THUNK __ZN14IOAudio2DeviceD2Ev, 0x32a0, 0x09f8, 0xfff0, 0xffff

// IOService overrides implemented by IOAudio2Device
// free() @ 0xfffffff009f834f4
IOA2_THUNK __ZN14IOAudio2Device4freeEv, 0x34f4, 0x09f8, 0xfff0, 0xffff
IOA2_THUNK _native_ioa2_super_free, 0x34f4, 0x09f8, 0xfff0, 0xffff
// init(OSDictionary *) @ 0xfffffff009f834a4
IOA2_THUNK __ZN14IOAudio2Device4initEP12OSDictionary, 0x34a4, 0x09f8, 0xfff0, 0xffff
// setProperties(OSObject *) @ 0xfffffff009f83910
IOA2_THUNK __ZN14IOAudio2Device13setPropertiesEP8OSObject, 0x3910, 0x09f8, 0xfff0, 0xffff
// configureReport @ 0xfffffff009f84844
IOA2_THUNK __ZN14IOAudio2Device15configureReportEP19IOReportChannelListjPvS2_, 0x4844, 0x09f8, 0xfff0, 0xffff
// updateReport @ 0xfffffff009f846fc
IOA2_THUNK __ZN14IOAudio2Device12updateReportEP19IOReportChannelListjPvS2_, 0x46fc, 0x09f8, 0xfff0, 0xffff
// start(IOService *) @ 0xfffffff009f835dc
IOA2_THUNK __ZN14IOAudio2Device5startEP9IOService, 0x35dc, 0x09f8, 0xfff0, 0xffff
IOA2_THUNK _native_ioa2_super_start, 0x35dc, 0x09f8, 0xfff0, 0xffff
// stop(IOService *) @ 0xfffffff009f83894
IOA2_THUNK __ZN14IOAudio2Device4stopEP9IOService, 0x3894, 0x09f8, 0xfff0, 0xffff
// newUserClient @ 0xfffffff009f83dac
IOA2_THUNK __ZN14IOAudio2Device13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient, 0x3dac, 0x09f8, 0xfff0, 0xffff

// IOAudio2Device virtual methods (vt+0x540 .. vt+0x620)
// 0x540 isIOEngineRunning() const @ 0xfffffff009f839fc
IOA2_THUNK __ZNK14IOAudio2Device17isIOEngineRunningEv, 0x39fc, 0x09f8, 0xfff0, 0xffff
// 0x548 startIOEngine() @ 0xfffffff009f83a0c
IOA2_THUNK __ZN14IOAudio2Device13startIOEngineEv, 0x3a0c, 0x09f8, 0xfff0, 0xffff
IOA2_THUNK _native_ioa2_super_startIOEngine, 0x3a0c, 0x09f8, 0xfff0, 0xffff
// 0x550 stopIOEngine() @ 0xfffffff009f83b3c
IOA2_THUNK __ZN14IOAudio2Device12stopIOEngineEv, 0x3b3c, 0x09f8, 0xfff0, 0xffff
IOA2_THUNK _native_ioa2_super_stopIOEngine, 0x3b3c, 0x09f8, 0xfff0, 0xffff
// 0x558 startIOEngineWithFlags(uint32_t, uint64_t *) @ 0xfffffff009f83c68
IOA2_THUNK __ZN14IOAudio2Device22startIOEngineWithFlagsEjPy, 0x3c68, 0x09f8, 0xfff0, 0xffff
IOA2_THUNK _native_ioa2_super_startIOEngineWithFlags, 0x3c68, 0x09f8, 0xfff0, 0xffff
// 0x560 stopIOEngineWithFlags(uint32_t, uint64_t *) @ 0xfffffff009f83ccc
IOA2_THUNK __ZN14IOAudio2Device21stopIOEngineWithFlagsEjPy, 0x3ccc, 0x09f8, 0xfff0, 0xffff
IOA2_THUNK _native_ioa2_super_stopIOEngineWithFlags, 0x3ccc, 0x09f8, 0xfff0, 0xffff
// 0x568 @ 0xfffffff009f83d30
IOA2_THUNK __ZN14IOAudio2Device12_ioa2Slot568Eyyyyyy, 0x3d30, 0x09f8, 0xfff0, 0xffff
// 0x570 getIOEngineStatus() const @ 0xfffffff009f83d6c
IOA2_THUNK __ZNK14IOAudio2Device17getIOEngineStatusEv, 0x3d6c, 0x09f8, 0xfff0, 0xffff
IOA2_THUNK _native_ioa2_super_getIOEngineStatus, 0x3d6c, 0x09f8, 0xfff0, 0xffff
// 0x578 @ 0xfffffff009f83d3c
IOA2_THUNK __ZN14IOAudio2Device12_ioa2Slot578Ejjj, 0x3d3c, 0x09f8, 0xfff0, 0xffff
// 0x580 @ 0xfffffff009f83d4c
IOA2_THUNK __ZN14IOAudio2Device12_ioa2Slot580Ejj, 0x3d4c, 0x09f8, 0xfff0, 0xffff
// 0x588 @ 0xfffffff009f83d5c
IOA2_THUNK __ZN14IOAudio2Device12_ioa2Slot588Eyyyyyy, 0x3d5c, 0x09f8, 0xfff0, 0xffff
// 0x590 @ 0xfffffff009f84060
IOA2_THUNK __ZN14IOAudio2Device12_ioa2Slot590EP24IOAudio2DeviceUserClient, 0x4060, 0x09f8, 0xfff0, 0xffff
// 0x598 registerNotificationPort(ipc_port *, uint32_t, uint32_t) @ 0xfffffff009f84118
IOA2_THUNK __ZN14IOAudio2Device24registerNotificationPortEP8ipc_portjj, 0x4118, 0x09f8, 0xfff0, 0xffff
// 0x5a0 sendSingleNotification @ 0xfffffff009f84148
IOA2_THUNK __ZN14IOAudio2Device22sendSingleNotificationEjjjjyy, 0x4148, 0x09f8, 0xfff0, 0xffff
// 0x5a8 sendMultiNotification @ 0xfffffff009f841b4
IOA2_THUNK __ZN14IOAudio2Device21sendMultiNotificationEjPK20IOAudio2Notification, 0x41b4, 0x09f8, 0xfff0, 0xffff
// 0x5b0 clientMemoryForType @ 0xfffffff009f842ac
IOA2_THUNK __ZN14IOAudio2Device19clientMemoryForTypeEjPjPP18IOMemoryDescriptor, 0x42ac, 0x09f8, 0xfff0, 0xffff
// 0x5b8 setControlValue @ 0xfffffff009f84430
IOA2_THUNK __ZN14IOAudio2Device15setControlValueEjjPj, 0x4430, 0x09f8, 0xfff0, 0xffff
// 0x5c0 setMultiControlValue @ 0xfffffff009f84448
IOA2_THUNK __ZN14IOAudio2Device20setMultiControlValueEPjS0_yPy, 0x4448, 0x09f8, 0xfff0, 0xffff
// 0x5c8 moveBlockControlData @ 0xfffffff009f84458
IOA2_THUNK __ZN14IOAudio2Device20moveBlockControlDataEjjj, 0x4458, 0x09f8, 0xfff0, 0xffff
// 0x5d0 requestConfigChange @ 0xfffffff009f84468
IOA2_THUNK __ZN14IOAudio2Device19requestConfigChangeEjjyy, 0x4468, 0x09f8, 0xfff0, 0xffff
// 0x5d8 handleConfigChange @ 0xfffffff009f8458c
IOA2_THUNK __ZN14IOAudio2Device18handleConfigChangeEP20IOAudio2Notificationy, 0x458c, 0x09f8, 0xfff0, 0xffff
// 0x5e0 @ 0xfffffff009f84678
IOA2_THUNK __ZN14IOAudio2Device12_ioa2Slot5e0EPvy, 0x4678, 0x09f8, 0xfff0, 0xffff
// 0x5e8 requestStreamFormatChange @ 0xfffffff009f84688
IOA2_THUNK __ZN14IOAudio2Device25requestStreamFormatChangeEjP14IOAudio2Formaty, 0x4688, 0x09f8, 0xfff0, 0xffff
// 0x5f0 setStreamActive @ 0xfffffff009f84698
IOA2_THUNK __ZN14IOAudio2Device15setStreamActiveEjj, 0x4698, 0x09f8, 0xfff0, 0xffff
// 0x5f8 exchangeData @ 0xfffffff009f846a4
IOA2_THUNK __ZN14IOAudio2Device12exchangeDataEjjj, 0x46a4, 0x09f8, 0xfff0, 0xffff
// 0x600 setClientDescription @ 0xfffffff009f846b4
IOA2_THUNK __ZN14IOAudio2Device20setClientDescriptionEyx, 0x46b4, 0x09f8, 0xfff0, 0xffff
// 0x608 getIOBufferForStream @ 0xfffffff009f846c0
IOA2_THUNK __ZN14IOAudio2Device20getIOBufferForStreamEjPjPP18IOMemoryDescriptor, 0x46c0, 0x09f8, 0xfff0, 0xffff
// 0x610 getDataExchangeBlock @ 0xfffffff009f846d0
IOA2_THUNK __ZN14IOAudio2Device20getDataExchangeBlockEjPjPP18IOMemoryDescriptor, 0x46d0, 0x09f8, 0xfff0, 0xffff
// 0x618 getBlockControlBuffer @ 0xfffffff009f846e0
IOA2_THUNK __ZN14IOAudio2Device21getBlockControlBufferEjPjPP18IOMemoryDescriptor, 0x46e0, 0x09f8, 0xfff0, 0xffff
// 0x620 performConfigChange @ 0xfffffff009f846f0
IOA2_THUNK __ZN14IOAudio2Device19performConfigChangeEP20IOAudio2Notification, 0x46f0, 0x09f8, 0xfff0, 0xffff
