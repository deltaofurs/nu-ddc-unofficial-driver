/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * precomp.h - Common WDM PortCls WaveRT kernel headers and adapter contract
 * for nuddc_ks.sys (WATERFALL NU-DDC Hybrid Mode child audio driver).
 *
 * Target: Windows 10 2004-22H2 (NTDDI_WIN10_VB / Build 19045), WDM x64,
 * C++ /kernel /W4 /WX, zero FPU/SSE usage, pure 7-bit ASCII.
 */
#pragma once

#ifndef POOL_NX_OPTIN
#define POOL_NX_OPTIN 1
#endif

/* Inline KeGetCurrentIrql (mov rax, cr8) instead of ntoskrnl IAT call */
#ifndef NT_INLINE_GET_CURRENT_IRQL
#define NT_INLINE_GET_CURRENT_IRQL 1
#endif

/* Suppress legacy inline operator new/delete in stdunk.h (avoids C4595/C4996) */
#ifndef _NEW_DELETE_OPERATORS_
#define _NEW_DELETE_OPERATORS_
#endif

#pragma warning(push)
#pragma warning(disable: 4100) /* unreferenced formal parameter in WDK inlines */
#pragma warning(disable: 4201) /* nameless struct/union in WDK headers */
#pragma warning(disable: 4214) /* bit field types other than int */
#include <ntddk.h>
#include <devpropdef.h>
#include <portcls.h>
#include <ks.h>
#include <ksmedia.h>
#include <stdunk.h>
#include <ntintsafe.h>
#pragma warning(pop)

#include "../include/nuddc_abi.h"
#include "../include/nuddc_ks_bus.h"

/* 4-byte PoolMon tags (little-endian display) */
#define NUDDC_KS_TAG_OBJ   'KDUW'  /* Adapter / miniport / stream C++ objects */
#define NUDDC_KS_TAG_BUF   'WDUN'  /* WaveRT non-paged fallback audio buffer */

/* Debug-only logging (compiled out completely in Release builds) */
#ifdef DBG
#define NUDDC_KS_LOG_ERR(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVAUDIO_ID, DPFLTR_ERROR_LEVEL, "[nuddc_ks][ERR] " fmt "\n", __VA_ARGS__)
#define NUDDC_KS_LOG_WARN(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVAUDIO_ID, DPFLTR_WARNING_LEVEL, "[nuddc_ks][WRN] " fmt "\n", __VA_ARGS__)
#define NUDDC_KS_LOG_INFO(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVAUDIO_ID, DPFLTR_INFO_LEVEL, "[nuddc_ks][INF] " fmt "\n", __VA_ARGS__)
#else
#define NUDDC_KS_LOG_ERR(fmt, ...)  ((void)0)
#define NUDDC_KS_LOG_WARN(fmt, ...) ((void)0)
#define NUDDC_KS_LOG_INFO(fmt, ...) ((void)0)
#endif

/* Non-inline kernel C++ pool allocators (defined in adapter.cpp using ExAllocatePool2) */
void* __cdecl operator new(_In_ size_t Size, _In_ POOL_FLAGS PoolFlags, _In_ ULONG Tag);
void __cdecl operator delete(_In_opt_ void* Ptr) noexcept;
void __cdecl operator delete(_In_opt_ void* Ptr, _In_ size_t Size) noexcept;
void __cdecl operator delete(_In_opt_ void* Ptr, _In_ POOL_FLAGS PoolFlags, _In_ ULONG Tag) noexcept;

/* Wave filter pin and node indices */
enum NUDDC_WAVE_PIN_ID {
    NUDDC_WAVE_PIN_HOST_SINK  = 0, /* Host render sink pin (WASAPI Shared & Exclusive) */
    NUDDC_WAVE_PIN_BRIDGE_OUT = 1  /* Hardwired bridge output to Topology pin 0 */
};

enum NUDDC_WAVE_NODE_ID {
    NUDDC_WAVE_NODE_DAC = 0
};

/* Topology filter pin indices (zero HW Volume/Mute nodes) */
enum NUDDC_TOPO_PIN_ID {
    NUDDC_TOPO_PIN_WAVEOUT_IN  = 0, /* KSPIN_TOPO_WAVEOUT_SOURCE (from Wave pin 1) */
    NUDDC_TOPO_PIN_SPEAKER_OUT = 1  /* KSNODETYPE_SPEAKER bridge destination */
};

/* Private COM interface GUID for child adapter common object:
 * {6E3D7A41-9B12-4F8C-A310-20B130660021} */
DEFINE_GUID(IID_INuddcKsAdapter,
    0x6e3d7a41, 0x9b12, 0x4f8c, 0xa3, 0x10, 0x20, 0xb1, 0x30, 0x66, 0x00, 0x21);

class CMiniportWaveRTStream;

/* Cached non-virtual hot-path handles owned by CAdapterCommon for stream lifetime */
struct NUDDC_KS_FAST_BUS_HANDLES {
    PVOID                         BusContext;
    PFN_NUDDC_KS_GET_POSITION     GetPosition;
    PFN_NUDDC_KS_SET_WRITE_PACKET SetWritePacket;
    const volatile LONG*          DeviceRemovedFlag;
};

DECLARE_INTERFACE_(INuddcKsAdapter, IUnknown)
{
    DEFINE_ABSTRACT_UNKNOWN()

    STDMETHOD_(const NUDDC_KS_CAPS*, GetCaps)(THIS) PURE;
    STDMETHOD_(BOOLEAN, IsDeviceRemoved)(THIS) PURE;
    STDMETHOD_(BOOLEAN, IsInD0)(THIS) PURE;
    STDMETHOD_(NTSTATUS, GetFastBusHandles)(THIS_ _Out_ NUDDC_KS_FAST_BUS_HANDLES* OutHandles) PURE;

    /* PASSIVE_LEVEL stream lifecycle & power lock (KMUTEX: preserves PASSIVE_LEVEL) */
    STDMETHOD_(VOID, AcquireStreamLock)(THIS) PURE;
    STDMETHOD_(VOID, ReleaseStreamLock)(THIS) PURE;
    STDMETHOD_(VOID, RegisterActiveStream)(THIS_ _In_ CMiniportWaveRTStream* Stream) PURE;
    STDMETHOD_(VOID, UnregisterActiveStream)(THIS_ _In_ CMiniportWaveRTStream* Stream) PURE;

    /* Parent direct kernel bus bridge wrappers */
    STDMETHOD_(NTSTATUS, OpenWaveRtStream)(THIS_ _Out_ PVOID* OutStreamHandle) PURE;
    STDMETHOD_(NTSTATUS, AttachWaveRtBuffer)(THIS_ _In_ PVOID StreamHandle, _In_ const NUDDC_KS_BUFFER_DESC* BufferDesc) PURE;
    STDMETHOD_(VOID, DetachWaveRtBuffer)(THIS_ _In_ PVOID StreamHandle) PURE;
    STDMETHOD_(NTSTATUS, RegisterNotifyEvent)(THIS_ _In_ PVOID StreamHandle, _In_ PKEVENT NotificationEvent) PURE;
    STDMETHOD_(NTSTATUS, UnregisterNotifyEvent)(THIS_ _In_ PVOID StreamHandle, _In_ PKEVENT NotificationEvent) PURE;
    STDMETHOD_(NTSTATUS, StartWaveRtStream)(THIS_ _In_ PVOID StreamHandle, _In_ uint32_t SampleRateHz, _In_ uint32_t ValidBitsPerSample) PURE;
    STDMETHOD_(VOID, StopWaveRtStream)(THIS_ _In_ PVOID StreamHandle, _In_ BOOLEAN ResetPosition) PURE;
    STDMETHOD_(VOID, CloseWaveRtStream)(THIS_ _In_ PVOID StreamHandle) PURE;
    STDMETHOD_(VOID, SignalNotifyEvents)(THIS_ _In_ PVOID StreamHandle) PURE;
};

typedef INuddcKsAdapter* PNUDDC_KS_ADAPTER;

/* Shared PAGE COM, scalar zero-fill, & property helpers (implemented in adapter.cpp) */
_IRQL_requires_(PASSIVE_LEVEL)
__declspec(noinline)
VOID
NuddcKsZeroMemScalar(
    _Out_writes_bytes_all_(Bytes) PVOID  Dst,
    _In_                          SIZE_T Bytes
);

struct NUDDC_QI_ENTRY {
    const GUID* Iid;
    PVOID       InterfacePtr;
};

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcQueryInterfaceTable(
    _In_reads_(Count) const NUDDC_QI_ENTRY* Table,
    _In_              ULONG                 Count,
    _In_              REFIID                Interface,
    _COM_Outptr_      PVOID*                Object
);

_IRQL_requires_(PASSIVE_LEVEL)
VOID
NuddcReleaseUnknown(
    _Inout_ PUNKNOWN* Ptr
);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcPropertyHandlerBasicSupport(
    _In_ PPCPROPERTY_REQUEST PropertyRequest,
    _In_ ULONG               AccessFlags,
    _In_ ULONG               PropTypeId
);

/* Miniport factory declarations */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
CreateMiniportWaveRT(
    _Out_ PUNKNOWN*   OutUnknown,
    _In_opt_ PUNKNOWN OuterUnknown
);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
CreateMiniportTopology(
    _Out_ PUNKNOWN*   OutUnknown,
    _In_opt_ PUNKNOWN OuterUnknown
);
