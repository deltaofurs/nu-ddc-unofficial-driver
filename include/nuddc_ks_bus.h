/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * nuddc_ks_bus.h - Kernel-only direct bus interface between:
 *   - Parent KMDF 1.31 USB driver (nuddc_drv.sys, C)
 *   - Child WDM PortCls WaveRT miniport driver (nuddc_ks.sys, C++)
 *
 * Queried via IRP_MN_QUERY_INTERFACE on static child PDO
 * NUDDC_ENUM\VID_20B1&PID_3066&KS using GUID_NUDDC_KS_BUS_INTERFACE.
 *
 * InterfaceReference / InterfaceDereference MUST reference/dereference the
 * parent WDFDEVICE so parent context stays valid until child IRP_MN_REMOVE_DEVICE.
 */
#pragma once

#ifndef _KERNEL_MODE
#error "nuddc_ks_bus.h is for kernel-mode drivers only."
#endif

#include <ntddk.h>
#include <guiddef.h>
#include "nuddc_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Direct KS Bus Interface GUID: {6E3D7A41-9B12-4F8C-A310-20B130660020} */
DEFINE_GUID(GUID_NUDDC_KS_BUS_INTERFACE,
    0x6e3d7a41, 0x9b12, 0x4f8c, 0xa3, 0x10, 0x20, 0xb1, 0x30, 0x66, 0x00, 0x20);

#define NUDDC_KS_BUS_INTERFACE_GUID_INIT \
    { 0x6e3d7a41UL, 0x9b12U, 0x4f8cU, { 0xa3U, 0x10U, 0x20U, 0xb1U, 0x30U, 0x66U, 0x00U, 0x20U } }

#define NUDDC_KS_BUS_INTERFACE_VERSION        2U
#define NUDDC_KS_BUS_INTERFACE_CALLBACK_COUNT 13U

/* Static child PDO identification strings (must match inf/nuddc_ks.inf) */
#define NUDDC_KS_CHILD_DEVICE_ID       L"NUDDC_ENUM\\VID_20B1&PID_3066&KS"
#define NUDDC_KS_CHILD_HARDWARE_ID     L"NUDDC_ENUM\\VID_20B1&PID_3066&KS"
#define NUDDC_KS_CHILD_INSTANCE_ID     L"0"

/* WaveRT bounds shared by parent and child */
#define NUDDC_KS_MAX_NOTIFY_EVENTS     8U
#define NUDDC_KS_MAX_WAVERT_BYTES      (4U * 1024U * 1024U) /* 4 MB max cyclic buffer */

/* SetWritePacket Flags (decoupled from <ks.h> so parent KMDF driver stays KS-free) */
#define NUDDC_KS_WRITE_PKT_FLAG_EOS    0x00000001U

typedef struct _NUDDC_KS_CAPS {
    uint32_t AbiVersion;
    uint32_t SupportedRatesMask; /* NUDDC_RATE_BIT_* (v1 PCM <= 384 kHz) */
    uint32_t Channels;           /* 2 */
    uint32_t ContainerBits;      /* 32 */
    uint32_t FrameStrideBytes;   /* 8 */
    uint8_t  HardwarePresent;    /* 1 if parent USB hardware is attached */
    uint8_t  DeviceInD0;         /* 1 if parent USB device is in D0 */
    uint8_t  Reserved[2];
} NUDDC_KS_CAPS, *PNUDDC_KS_CAPS;

typedef struct _NUDDC_KS_BUFFER_DESC {
    PMDL     DmaMdl;             /* Dedicated DMA MDL covering KernelVa..ActualBytes */
    PVOID    KernelVa;           /* Page-aligned non-paged kernel VA of WaveRT buffer */
    uint32_t ActualBytes;        /* Exact cyclic buffer byte length (mult of FrameStrideBytes * max(1, NotificationCount)) */
    uint32_t NotificationCount;  /* 0=Push (AllocateAudioBuffer), 1..8=Event-driven (typical: 2) */
    uint8_t  IsContiguous;       /* 1 if allocated via MmAllocateContiguousNodeMemory */
    uint8_t  IsBelow4GB;         /* 1 if physically allocated < 4 GB (32-bit xHCI DMA safe) */
    uint8_t  No64kBoundarySplit; /* 1 if <=64KB buffer guaranteed inside single 64KB boundary */
    uint8_t  FrameStrideBytes;   /* 4 (16-bit), 6 (24-bit packed), or 8/0 (32-bit Zero-Copy) */
} NUDDC_KS_BUFFER_DESC, *PNUDDC_KS_BUFFER_DESC;

typedef struct _NUDDC_KS_POSITION {
    uint64_t PlayByteOffset;        /* Exact DMA-completed byte offset mod ActualBytes (never interpolated) */
    uint64_t WriteByteOffset;       /* Exact DMA-submitted byte offset mod ActualBytes (Push overwrite guard) */
    uint64_t CompletedFrames;       /* Cumulative frames completed since STOP (PresentationPosition) */
    uint64_t CompletedPackets;      /* Cumulative full WaveRT packets completed since STOP */
    uint64_t LastCompletedQpcTicks; /* QPC timestamp paired with CompletedFrames */
    uint8_t  HardwarePresent;       /* 1 if parent USB hardware is still attached */
    uint8_t  IsRunning;             /* 1 if USB stream is actively running for WASAPI */
    uint8_t  StreamError;           /* 1 if parent USB stream faulted into NUDDC_STATE_ERROR */
    uint8_t  Reserved0;
    uint32_t Reserved1;
} NUDDC_KS_POSITION, *PNUDDC_KS_POSITION;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_KS_POSITION) == 48, "NUDDC_KS_POSITION must be 48B");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_KS_POSITION, StreamError) == 42, "StreamError offset must be 42");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_KS_POSITION, Reserved0) == 43, "Reserved0 offset must be 43");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_KS_POSITION, Reserved1) == 44, "Reserved1 offset must be 44");

/* 13-entry direct kernel function table */

typedef
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
(*PFN_NUDDC_KS_QUERY_CAPS)(
    _In_ PVOID Context,
    _Out_ PNUDDC_KS_CAPS OutCaps
);

typedef
_IRQL_requires_(PASSIVE_LEVEL)
VOID
(*PFN_NUDDC_KS_NOTIFY_DETACHING)(
    _In_ PVOID Context
);

typedef
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
(*PFN_NUDDC_KS_OPEN_STREAM)(
    _In_ PVOID Context,
    _Out_ PVOID* OutStreamHandle
);

typedef
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
(*PFN_NUDDC_KS_ATTACH_BUFFER)(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ const NUDDC_KS_BUFFER_DESC* BufferDesc
);

typedef
_IRQL_requires_(PASSIVE_LEVEL)
VOID
(*PFN_NUDDC_KS_DETACH_BUFFER)(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle
);

typedef
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS
(*PFN_NUDDC_KS_REGISTER_EVENT)(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ PKEVENT NotificationEvent
);

typedef
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS
(*PFN_NUDDC_KS_UNREGISTER_EVENT)(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ PKEVENT NotificationEvent
);

typedef
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
(*PFN_NUDDC_KS_START_STREAM)(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ uint32_t SampleRateHz,
    _In_ uint32_t ValidBitsPerSample
);

typedef
_IRQL_requires_(PASSIVE_LEVEL)
VOID
(*PFN_NUDDC_KS_STOP_STREAM)(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ BOOLEAN ResetPosition
);

typedef
_IRQL_requires_(PASSIVE_LEVEL)
VOID
(*PFN_NUDDC_KS_CLOSE_STREAM)(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle
);

typedef
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS
(*PFN_NUDDC_KS_GET_POSITION)(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _Out_ PNUDDC_KS_POSITION OutPosition
);

typedef
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS
(*PFN_NUDDC_KS_SET_WRITE_PACKET)(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ ULONG PacketNumber,
    _In_ ULONG Flags,
    _In_ ULONG EosPacketLength
);

typedef
_IRQL_requires_max_(DISPATCH_LEVEL)
VOID
(*PFN_NUDDC_KS_SIGNAL_NOTIFY_EVENTS)(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle
);

typedef struct _NUDDC_KS_BUS_INTERFACE {
    INTERFACE                         InterfaceHeader;
    PFN_NUDDC_KS_QUERY_CAPS           QueryCaps;
    PFN_NUDDC_KS_NOTIFY_DETACHING     NotifyChildDetaching;
    PFN_NUDDC_KS_OPEN_STREAM          OpenWaveRtStream;
    PFN_NUDDC_KS_ATTACH_BUFFER        AttachWaveRtBuffer;
    PFN_NUDDC_KS_DETACH_BUFFER        DetachWaveRtBuffer;
    PFN_NUDDC_KS_REGISTER_EVENT       RegisterNotifyEvent;
    PFN_NUDDC_KS_UNREGISTER_EVENT     UnregisterNotifyEvent;
    PFN_NUDDC_KS_START_STREAM         StartWaveRtStream;
    PFN_NUDDC_KS_STOP_STREAM          StopWaveRtStream;
    PFN_NUDDC_KS_CLOSE_STREAM         CloseWaveRtStream;
    PFN_NUDDC_KS_GET_POSITION         GetPosition;
    PFN_NUDDC_KS_SET_WRITE_PACKET     SetWritePacket;
    PFN_NUDDC_KS_SIGNAL_NOTIFY_EVENTS SignalNotifyEvents;
} NUDDC_KS_BUS_INTERFACE, *PNUDDC_KS_BUS_INTERFACE;

NUDDC_STATIC_ASSERT(
    sizeof(NUDDC_KS_BUS_INTERFACE) ==
    NUDDC_OFFSET_OF(NUDDC_KS_BUS_INTERFACE, QueryCaps) +
        (NUDDC_KS_BUS_INTERFACE_CALLBACK_COUNT * sizeof(PVOID)),
    "NUDDC_KS_BUS_INTERFACE must contain 13 contiguous function pointers after InterfaceHeader"
);
NUDDC_STATIC_ASSERT(
    NUDDC_OFFSET_OF(NUDDC_KS_BUS_INTERFACE, SignalNotifyEvents) ==
    NUDDC_OFFSET_OF(NUDDC_KS_BUS_INTERFACE, QueryCaps) + (12U * sizeof(PVOID)),
    "SignalNotifyEvents must reside at callback slot 12 (end of NUDDC_KS_BUS_INTERFACE)"
);

#ifdef __cplusplus
}
#endif
