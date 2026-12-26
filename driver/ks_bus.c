/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * ks_bus.c - Static child PDO enumeration (NUDDC_ENUM\VID_20B1&PID_3066&KS)
 * gated by Hardware Key EnableWasapiChild (0=ASIO-Only, 1=Hybrid) and
 * direct 12-function kernel bus interface (GUID_NUDDC_KS_BUS_INTERFACE).
 *
 * - All lifetime/hardware control methods serialize on DevCtx->ControlLock.
 * - Hot CPU #2 GetPosition reads 64B PosSnap lock-free via seqlock (16 retries, SpinLock fallback).
 * - Hot CPU #2 SetWritePacket updates 64B ProdLine.WriteStatePacked lock-free via epoch-checked
 *   64-bit CAS (zero SpinLock contention with CPU #1 xHCI DPC).
 * - PAUSE (ResetPosition==FALSE) strictly preserves ResetEpoch & ProdLine.WriteStatePacked so
 *   PAUSE->RUN and pre-RUN SetWritePacket packets survive intact.
 * - Parent WDFDEVICE is real-referenced via InterfaceReference/InterfaceDereference
 *   so DevCtx cannot be freed until nuddc_ks.sys completes IRP_MN_REMOVE_DEVICE.
 */
#include "precomp.h"
#include "trace.h"
#include "ks_bus.h"
#include "stream_engine.h"

/* Forward declarations for 12-entry bus interface table (exact SAL IRQL match) */
static VOID     NuddcKsBusInterfaceRef(_In_ PVOID Context);
static VOID     NuddcKsBusInterfaceDeref(_In_ PVOID Context);
_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS NuddcKsQueryCaps(_In_ PVOID Context, _Out_ PNUDDC_KS_CAPS OutCaps);
_IRQL_requires_(PASSIVE_LEVEL)
static VOID     NuddcKsNotifyChildDetaching(_In_ PVOID Context);
_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS NuddcKsOpenWaveRtStream(_In_ PVOID Context, _Out_ PVOID* OutStreamHandle);
_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS NuddcKsAttachWaveRtBuffer(_In_ PVOID Context, _In_ PVOID StreamHandle, _In_ const NUDDC_KS_BUFFER_DESC* BufferDesc);
_IRQL_requires_(PASSIVE_LEVEL)
static VOID     NuddcKsDetachWaveRtBuffer(_In_ PVOID Context, _In_ PVOID StreamHandle);
_IRQL_requires_max_(DISPATCH_LEVEL)
static NTSTATUS NuddcKsRegisterNotifyEvent(_In_ PVOID Context, _In_ PVOID StreamHandle, _In_ PKEVENT NotificationEvent);
_IRQL_requires_max_(DISPATCH_LEVEL)
static NTSTATUS NuddcKsUnregisterNotifyEvent(_In_ PVOID Context, _In_ PVOID StreamHandle, _In_ PKEVENT NotificationEvent);
_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS NuddcKsStartWaveRtStream(_In_ PVOID Context, _In_ PVOID StreamHandle, _In_ uint32_t SampleRateHz, _In_ uint32_t ValidBitsPerSample);
_IRQL_requires_(PASSIVE_LEVEL)
static VOID     NuddcKsStopWaveRtStream(_In_ PVOID Context, _In_ PVOID StreamHandle, _In_ BOOLEAN ResetPosition);
_IRQL_requires_(PASSIVE_LEVEL)
static VOID     NuddcKsCloseWaveRtStream(_In_ PVOID Context, _In_ PVOID StreamHandle);
_IRQL_requires_max_(DISPATCH_LEVEL)
static NTSTATUS NuddcKsGetPosition(_In_ PVOID Context, _In_ PVOID StreamHandle, _Out_ PNUDDC_KS_POSITION OutPosition);
_IRQL_requires_max_(DISPATCH_LEVEL)
static NTSTATUS NuddcKsSetWritePacket(_In_ PVOID Context, _In_ PVOID StreamHandle, _In_ ULONG PacketNumber, _In_ ULONG Flags, _In_ ULONG EosPacketLength);

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, NuddcKsBusInitInDeviceAdd)
#pragma alloc_text(PAGE, NuddcKsQueryCaps)
#pragma alloc_text(PAGE, NuddcKsNotifyChildDetaching)
#pragma alloc_text(PAGE, NuddcKsOpenWaveRtStream)
#pragma alloc_text(PAGE, NuddcKsAttachWaveRtBuffer)
#pragma alloc_text(PAGE, NuddcKsDetachWaveRtBuffer)
#pragma alloc_text(PAGE, NuddcKsStartWaveRtStream)
#pragma alloc_text(PAGE, NuddcKsStopWaveRtStream)
#pragma alloc_text(PAGE, NuddcKsCloseWaveRtStream)
#endif

/* Cold/control spinlock helpers (hot GetPosition & SetWritePacket are 100% lock-free) */
static __forceinline void
NuddcKsAcquireLock(
    _Inout_ PKSPIN_LOCK Lock,
    _Out_ PKIRQL OldIrql
)
{
    KeAcquireSpinLock(Lock, OldIrql);
}

static __forceinline void
NuddcKsReleaseLock(
    _Inout_ PKSPIN_LOCK Lock,
    _In_ KIRQL OldIrql
)
{
    KeReleaseSpinLock(Lock, OldIrql);
}

static __forceinline BOOLEAN
NuddcKsValidateHandleLocked(
    _In_ const NUDDC_KS_STATE* Ks,
    _In_ PVOID StreamHandle
)
{
    if (!Ks->StreamOpen || Ks->StreamToken == 0U || StreamHandle == NULL) {
        return FALSE;
    }
    return ((ULONG_PTR)StreamHandle == (ULONG_PTR)Ks->StreamToken) ? TRUE : FALSE;
}

/*
 * K-OPT-4: Natural-alignment (8B) stack copy of hot PosSnap fields, avoiding
 * 64B dynamic stack realignment (and rsp, -64) in CPU #2 GetPosition/SetWritePacket.
 */
typedef struct _NUDDC_KS_POS_SNAP_COPY {
    uint64_t CompletedFrames;
    uint64_t CompletedPackets;
    uint64_t LastCompletedQpcTicks;
    uint32_t StreamToken;
    uint32_t PlayRingCursorFrames;
    uint32_t WriteRingCursorFrames;
    uint32_t BufferFrames;
    uint32_t PacketFrames;
    uint16_t ResetEpoch;
    uint8_t  StreamOpen;
    uint8_t  BufferAttached;
    uint8_t  NotificationCount;
    uint8_t  IsRunning;
    uint8_t  FrameStrideBytes;
} NUDDC_KS_POS_SNAP_COPY, *PNUDDC_KS_POS_SNAP_COPY;

/*
 * Lock-free seqlock reader for 64B PosSnap (CPU #2 GetPosition & SetWritePacket).
 * Enforces mandatory compiler barrier BEFORE closing Seq read (Skeptic #129 Sec. 2.3).
 */
static __declspec(noinline) BOOLEAN
NuddcKsReadPosSnapLockFree(
    _In_ PNUDDC_HOT_RUNTIME Hot,
    _Out_ PNUDDC_KS_POS_SNAP_COPY OutSnap
)
{
    const volatile NUDDC_KS_POS_SNAPSHOT* snap = &Hot->PosSnap;
    uint32_t                              tries;

    for (tries = 0U; tries < 16U; ++tries) {
        LONG s1 = ReadAcquire(&Hot->PosSnap.Seq);
        LONG s2;

        if ((s1 & 1L) != 0L) {
            YieldProcessor();
            continue;
        }

        OutSnap->StreamToken           = snap->StreamToken;
        OutSnap->CompletedFrames       = snap->CompletedFrames;
        OutSnap->CompletedPackets      = snap->CompletedPackets;
        OutSnap->LastCompletedQpcTicks = snap->LastCompletedQpcTicks;
        OutSnap->PlayRingCursorFrames  = snap->PlayRingCursorFrames;
        OutSnap->WriteRingCursorFrames = snap->WriteRingCursorFrames;
        OutSnap->BufferFrames          = snap->BufferFrames;
        OutSnap->PacketFrames          = snap->PacketFrames;
        OutSnap->ResetEpoch            = snap->ResetEpoch;
        OutSnap->StreamOpen            = snap->StreamOpen;
        OutSnap->BufferAttached        = snap->BufferAttached;
        OutSnap->NotificationCount     = snap->NotificationCount;
        OutSnap->IsRunning             = snap->IsRunning;
        OutSnap->FrameStrideBytes      = snap->FrameStrideBytes;

        _ReadWriteBarrier();
        s2 = ReadAcquire(&Hot->PosSnap.Seq);
        if (s1 == s2) {
            return TRUE;
        }
        YieldProcessor();
    }

    return FALSE;
}

/*
 * Publish consistent 64B WASAPI PosSnap cache line for lock-free CPU #2 readers.
 * Caller MUST hold DevCtx->Hot->LockLine.SpinLock (single non-paged .text instance).
 *
 * Opening odd Seq store uses WriteNoFence + _ReadWriteBarrier() so payload stores
 * cannot hoist above odd Seq on MSVC x64; closing even store uses WriteRelease.
 */
_Use_decl_annotations_
__declspec(noinline) void
NuddcKsPublishPosSnapLocked(
    PNUDDC_DEVICE_CONTEXT DevCtx,
    BOOLEAN IsRunning
)
{
    PNUDDC_KS_POS_SNAPSHOT snap = &DevCtx->Hot->PosSnap;
    const NUDDC_KS_STATE*  ks   = &DevCtx->Ks;
    LONG                   seq  = ReadNoFence(&snap->Seq);
    uint32_t               playCur;
    uint32_t               writeCur;

    playCur  = ks->PlayRingCursorFrames;
    writeCur = IsRunning ? ks->SubmitRingCursorFrames : playCur;

    WriteNoFence(&snap->Seq, seq + 1L);
    _ReadWriteBarrier();

    snap->StreamToken           = ks->StreamToken;
    snap->CompletedFrames       = ks->CompletedFrames;
    snap->CompletedPackets      = ks->CompletedPackets;
    snap->LastCompletedQpcTicks = ks->LastCompletedQpcTicks;
    snap->PlayRingCursorFrames  = playCur;
    snap->WriteRingCursorFrames = writeCur;
    snap->BufferFrames          = ks->BufferFrames;
    snap->PacketFrames          = ks->PacketFrames;
    snap->ResetEpoch            = ks->ResetEpoch;
    snap->StreamOpen            = ks->StreamOpen ? 1U : 0U;
    snap->BufferAttached        = ks->BufferAttached;
    snap->NotificationCount     = (uint8_t)ks->NotificationCount;
    snap->IsRunning             = IsRunning ? 1U : 0U;
    snap->FrameStrideBytes      = (ks->FrameStrideBytes != 0U)
                                ? ks->FrameStrideBytes
                                : (uint8_t)NUDDC_FRAME_STRIDE_BYTES;

    WriteRelease(&snap->Seq, seq + 2L);
}

/*
 * Reset WaveRT positions, bump ResetEpoch, and atomically reset ProdLine.WriteStatePacked
 * to (epoch << 48). Caller MUST hold DevCtx->Hot->LockLine.SpinLock and MUST follow with
 * NuddcKsPublishPosSnapLocked(DevCtx, FALSE).
 *
 * Called ONLY on Open / Attach / Detach / STOP(Reset) / Close -- NEVER on PAUSE!
 */
static __declspec(noinline) void
NuddcKsResetPositionsLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PNUDDC_KS_STATE ks = &DevCtx->Ks;
    uint64_t        resetPacked;

    ks->ResetEpoch++;
    ks->CompletedFrames        = 0ULL;
    ks->CompletedPackets       = 0ULL;
    ks->LastCompletedQpcTicks  = 0ULL;
    ks->SubmitRingCursorFrames = 0U;
    ks->PlayRingCursorFrames   = 0U;
    ks->PacketFrameAccum       = 0U;

    resetPacked = ((uint64_t)ks->ResetEpoch) << NUDDC_KS_WSTATE_EPOCH_SHIFT;
    (void)InterlockedExchange64(&DevCtx->Hot->ProdLine.WriteStatePacked, (LONG64)resetPacked);
}

/*
 * Non-paged SpinLock helpers called by PAGE-resident PASSIVE_LEVEL bus functions.
 * Keeping every KeAcquireSpinLock/KeReleaseSpinLock in .text strictly prevents
 * Bug Check 0xD1 (executing pageable code at DISPATCH_LEVEL under Driver Verifier).
 */
/* Shared locked cleanup of WaveRT buffer descriptors + position reset + PosSnap publish */
static __declspec(noinline) void
NuddcKsClearBufferAndResetLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PNUDDC_KS_STATE ks = &DevCtx->Ks;

    ks->BufferAttached     = 0U;
    ks->BufferIsContiguous = 0U;
    ks->BufferIsBelow4GB   = 0U;
    ks->BufferNo64kSplit   = 0U;
    ks->WaveRtDmaMdl       = NULL;
    ks->WaveRtKernelVa     = NULL;
    ks->BufferBytes        = 0U;
    ks->BufferFrames       = 0U;
    ks->NotificationCount  = 0U;
    ks->PacketFrames       = 0U;
    ks->FrameStrideBytes   = (uint8_t)NUDDC_FRAME_STRIDE_BYTES;
    NuddcKsResetPositionsLocked(DevCtx);
    NuddcKsPublishPosSnapLocked(DevCtx, FALSE);
}

static __declspec(noinline) void
NuddcKsOpenStreamLocked(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _Out_ PVOID* OutStreamHandle
)
{
    PNUDDC_HOT_RUNTIME hot = DevCtx->Hot;
    KIRQL              oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    DevCtx->Ks.StreamToken++;
    if (DevCtx->Ks.StreamToken == 0U) {
        DevCtx->Ks.StreamToken = 1U;
    }
    DevCtx->Ks.StreamOpen      = TRUE;
    DevCtx->Ks.StreamRateHz    = 0U;
    DevCtx->Ks.StreamValidBits = 32U;
    NuddcKsClearBufferAndResetLocked(DevCtx);
    *OutStreamHandle = (PVOID)(ULONG_PTR)DevCtx->Ks.StreamToken;
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

static __declspec(noinline) void
NuddcKsAttachBufferLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ const NUDDC_KS_BUFFER_DESC* BufferDesc,
    _In_ uint32_t BufFrames,
    _In_ uint32_t PacketFrames,
    _In_ uint8_t FrameStrideBytes
)
{
    PNUDDC_HOT_RUNTIME hot = DevCtx->Hot;
    KIRQL              oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    DevCtx->Ks.WaveRtDmaMdl       = BufferDesc->DmaMdl;
    DevCtx->Ks.WaveRtKernelVa     = BufferDesc->KernelVa;
    DevCtx->Ks.BufferBytes        = BufferDesc->ActualBytes;
    DevCtx->Ks.BufferFrames       = BufFrames;
    DevCtx->Ks.NotificationCount  = BufferDesc->NotificationCount;
    DevCtx->Ks.PacketFrames       = PacketFrames;
    DevCtx->Ks.FrameStrideBytes   = FrameStrideBytes;
    DevCtx->Ks.BufferIsContiguous = (BufferDesc->IsContiguous != 0U) ? 1U : 0U;
    DevCtx->Ks.BufferIsBelow4GB   = (BufferDesc->IsBelow4GB != 0U) ? 1U : 0U;
    DevCtx->Ks.BufferNo64kSplit   = (BufferDesc->No64kBoundarySplit != 0U) ? 1U : 0U;
    DevCtx->Ks.BufferAttached     = 1U;
    NuddcKsResetPositionsLocked(DevCtx);
    NuddcKsPublishPosSnapLocked(DevCtx, FALSE);
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

static __declspec(noinline) void
NuddcKsResetStateWithLock(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN ClearBuffer
)
{
    PNUDDC_HOT_RUNTIME hot = DevCtx->Hot;
    KIRQL              oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (ClearBuffer) {
        NuddcKsClearBufferAndResetLocked(DevCtx);
    } else {
        NuddcKsResetPositionsLocked(DevCtx);
        NuddcKsPublishPosSnapLocked(DevCtx, FALSE);
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

static __declspec(noinline) uint32_t
NuddcKsCloseStreamLocked(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _Out_writes_(NUDDC_KS_MAX_NOTIFY_EVENTS) PKEVENT* EventsToDeref,
    _Out_ PBOOLEAN OutClearedFormat
)
{
    PNUDDC_HOT_RUNTIME hot        = DevCtx->Hot;
    uint32_t           derefCount = 0U;
    BOOLEAN            clearedFmt = FALSE;
    uint32_t           i;
    KIRQL              oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    for (i = 0U; i < DevCtx->Ks.NotifyEventCount && i < NUDDC_KS_MAX_NOTIFY_EVENTS; ++i) {
        if (DevCtx->Ks.NotifyEvents[i] != NULL) {
            EventsToDeref[derefCount++] = DevCtx->Ks.NotifyEvents[i];
            DevCtx->Ks.NotifyEvents[i]  = NULL;
        }
    }
    DevCtx->Ks.NotifyEventCount = 0U;
    DevCtx->Ks.StreamRateHz     = 0U;
    DevCtx->Ks.StreamValidBits  = 32U;
    DevCtx->Ks.StreamOpen       = FALSE;
    if (DevCtx->Shm.StreamOwnerFile == NULL &&
        ReadAcquire(&DevCtx->ActiveStreamOwner) == NUDDC_OWNER_NONE) {
        PNUDDC_STREAM_ENGINE eng = &hot->Engine;
        eng->SampleRateHz   = 0U;
        eng->FormatTag      = NUDDC_FMT_NONE;
        eng->ActiveRateSlot = -1;
        clearedFmt          = TRUE;
    }
    NuddcKsClearBufferAndResetLocked(DevCtx);
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);

    *OutClearedFormat = clearedFmt;
    return derefCount;
}

/* =========================================================================
 * Interface Reference / Dereference (real WDFDEVICE lifetime pin)
 * ========================================================================= */

static VOID
NuddcKsBusInterfaceRef(
    _In_ PVOID Context
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    if (devCtx != NULL && devCtx->Device != NULL) {
        WdfObjectReference(devCtx->Device);
    }
}

static VOID
NuddcKsBusInterfaceDeref(
    _In_ PVOID Context
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    if (devCtx != NULL && devCtx->Device != NULL) {
        WdfObjectDereference(devCtx->Device);
    }
}

/* =========================================================================
 * Static Child PDO Enumeration (EnableWasapiChild Registry Gate)
 * ========================================================================= */

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcKsBusInitInDeviceAdd(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    WDFKEY                       hKey = NULL;
    ULONG                        enableWasapi = 0UL;
    NTSTATUS                     status;
    PWDFDEVICE_INIT              pdoInit = NULL;
    WDFDEVICE                    childPdo = NULL;
    WDF_DEVICE_PNP_CAPABILITIES  pnpCaps;
    WDF_DEVICE_POWER_CAPABILITIES powerCaps;
    NUDDC_KS_BUS_INTERFACE       busIf;
    WDF_QUERY_INTERFACE_CONFIG   qiConfig;

    DECLARE_CONST_UNICODE_STRING(valEnableWasapi, L"EnableWasapiChild");
    DECLARE_CONST_UNICODE_STRING(deviceId,        NUDDC_KS_CHILD_DEVICE_ID);
    DECLARE_CONST_UNICODE_STRING(hardwareId,      NUDDC_KS_CHILD_HARDWARE_ID);
    DECLARE_CONST_UNICODE_STRING(instanceId,      NUDDC_KS_CHILD_INSTANCE_ID);
    DECLARE_CONST_UNICODE_STRING(deviceDesc,      L"WATERFALL NU-DDC Audio (WaveRT)");
    DECLARE_CONST_UNICODE_STRING(deviceLocation,  L"WATERFALL NU-DDC USB Bus");

    PAGED_CODE();

    DevCtx->Ks.ChildPdo           = NULL;
    DevCtx->Ks.WasapiChildEnabled = FALSE;
    WriteRelease(&DevCtx->Ks.KsChildConnected, 0);

    status = WdfDeviceOpenRegistryKey(
        DevCtx->Device,
        PLUGPLAY_REGKEY_DEVICE,
        KEY_READ,
        WDF_NO_OBJECT_ATTRIBUTES,
        &hKey
    );
    if (NT_SUCCESS(status)) {
        status = WdfRegistryQueryULong(hKey, &valEnableWasapi, &enableWasapi);
        if (!NT_SUCCESS(status)) {
            enableWasapi = 0UL; /* Fail-safe to ASIO-Only when value is absent */
        }
        WdfRegistryClose(hKey);
        hKey = NULL;
    } else {
        enableWasapi = 0UL;
    }

    if (enableWasapi == 0UL) {
        NUDDC_LOG_INFO("EnableWasapiChild=0: ASIO-Only mode (zero child PDO)");
        return STATUS_SUCCESS;
    }

    pdoInit = WdfPdoInitAllocate(DevCtx->Device);
    if (pdoInit == NULL) {
        NUDDC_LOG_ERR("WdfPdoInitAllocate failed");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfDeviceInitSetDeviceType(pdoInit, FILE_DEVICE_KS);

    status = WdfPdoInitAssignDeviceID(pdoInit, &deviceId);
    if (!NT_SUCCESS(status)) {
        goto FailInit;
    }

    status = WdfPdoInitAddHardwareID(pdoInit, &hardwareId);
    if (!NT_SUCCESS(status)) {
        goto FailInit;
    }

    status = WdfPdoInitAssignInstanceID(pdoInit, &instanceId);
    if (!NT_SUCCESS(status)) {
        goto FailInit;
    }

    status = WdfPdoInitAddDeviceText(pdoInit, &deviceDesc, &deviceLocation, 0x0409);
    if (!NT_SUCCESS(status)) {
        goto FailInit;
    }

    WdfPdoInitSetDefaultLocale(pdoInit, 0x0409);

    status = WdfDeviceCreate(&pdoInit, WDF_NO_OBJECT_ATTRIBUTES, &childPdo);
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("WdfDeviceCreate(childPdo) failed: 0x%08X", status);
        /* Free pdoInit via FailInit if KMDF did not already clear it */
        goto FailInit;
    }

    WDF_DEVICE_PNP_CAPABILITIES_INIT(&pnpCaps);
    pnpCaps.Removable         = WdfTrue;
    pnpCaps.SurpriseRemovalOK = WdfTrue;
    pnpCaps.SilentInstall     = WdfTrue;
    /* Non-raw PDO by default unless WdfPdoInitAssignRawDevice is called */
    pnpCaps.Address           = 0;
    pnpCaps.UINumber          = 0;
    WdfDeviceSetPnpCapabilities(childPdo, &pnpCaps);

    WDF_DEVICE_POWER_CAPABILITIES_INIT(&powerCaps);
    powerCaps.DeviceD1 = WdfFalse;
    powerCaps.DeviceD2 = WdfFalse;
    powerCaps.WakeFromD0 = WdfFalse;
    powerCaps.WakeFromD1 = WdfFalse;
    powerCaps.WakeFromD2 = WdfFalse;
    powerCaps.WakeFromD3 = WdfFalse;
    powerCaps.DeviceState[PowerSystemWorking]   = PowerDeviceD0;
    powerCaps.DeviceState[PowerSystemSleeping1] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemSleeping2] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemSleeping3] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemHibernate] = PowerDeviceD3;
    powerCaps.DeviceState[PowerSystemShutdown]  = PowerDeviceD3;
    powerCaps.SystemWake = PowerSystemUnspecified;
    powerCaps.DeviceWake = PowerDeviceUnspecified;
    WdfDeviceSetPowerCapabilities(childPdo, &powerCaps);

    RtlZeroMemory(&busIf, sizeof(busIf));
    busIf.InterfaceHeader.Size                 = sizeof(NUDDC_KS_BUS_INTERFACE);
    busIf.InterfaceHeader.Version              = NUDDC_KS_BUS_INTERFACE_VERSION;
    busIf.InterfaceHeader.Context              = DevCtx;
    busIf.InterfaceHeader.InterfaceReference   = NuddcKsBusInterfaceRef;
    busIf.InterfaceHeader.InterfaceDereference = NuddcKsBusInterfaceDeref;

    busIf.QueryCaps             = NuddcKsQueryCaps;
    busIf.NotifyChildDetaching  = NuddcKsNotifyChildDetaching;
    busIf.OpenWaveRtStream      = NuddcKsOpenWaveRtStream;
    busIf.AttachWaveRtBuffer    = NuddcKsAttachWaveRtBuffer;
    busIf.DetachWaveRtBuffer    = NuddcKsDetachWaveRtBuffer;
    busIf.RegisterNotifyEvent   = NuddcKsRegisterNotifyEvent;
    busIf.UnregisterNotifyEvent = NuddcKsUnregisterNotifyEvent;
    busIf.StartWaveRtStream     = NuddcKsStartWaveRtStream;
    busIf.StopWaveRtStream      = NuddcKsStopWaveRtStream;
    busIf.CloseWaveRtStream     = NuddcKsCloseWaveRtStream;
    busIf.GetPosition           = NuddcKsGetPosition;
    busIf.SetWritePacket        = NuddcKsSetWritePacket;

    WDF_QUERY_INTERFACE_CONFIG_INIT(
        &qiConfig,
        (PINTERFACE)&busIf,
        &GUID_NUDDC_KS_BUS_INTERFACE,
        NULL
    );
    qiConfig.ImportInterface        = FALSE;
    qiConfig.SendQueryToParentStack = FALSE;

    status = WdfDeviceAddQueryInterface(childPdo, &qiConfig);
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("WdfDeviceAddQueryInterface(KS) failed: 0x%08X", status);
        WdfObjectDelete(childPdo);
        return status;
    }

    status = WdfFdoAddStaticChild(DevCtx->Device, childPdo);
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("WdfFdoAddStaticChild(KS) failed: 0x%08X", status);
        WdfObjectDelete(childPdo);
        return status;
    }

    DevCtx->Ks.ChildPdo           = childPdo;
    DevCtx->Ks.WasapiChildEnabled = TRUE;
    NUDDC_LOG_INFO("EnableWasapiChild=1: Hybrid mode static child PDO registered");
    return STATUS_SUCCESS;

FailInit:
    if (pdoInit != NULL) {
        WdfDeviceInitFree(pdoInit);
    }
    NUDDC_LOG_ERR("Static child PDO init failed: 0x%08X", status);
    return status;
}

/* =========================================================================
 * Helper: Signal All Registered WaveRT Notification Events Safely
 * ========================================================================= */

_IRQL_requires_max_(DISPATCH_LEVEL)
void
NuddcKsSignalAllNotifyEvents(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PNUDDC_HOT_RUNTIME hot = DevCtx->Hot;
    PNUDDC_KS_STATE    ks  = &DevCtx->Ks;
    PKEVENT            events[NUDDC_KS_MAX_NOTIFY_EVENTS];
    uint32_t           count = 0U;
    uint32_t           i;
    KIRQL              oldIrql;

    NuddcKsAcquireLock(&hot->LockLine.SpinLock, &oldIrql);
    for (i = 0U; i < ks->NotifyEventCount && i < NUDDC_KS_MAX_NOTIFY_EVENTS; ++i) {
        if (ks->NotifyEvents[i] != NULL) {
            ObReferenceObject(ks->NotifyEvents[i]);
            events[count++] = ks->NotifyEvents[i];
        }
    }
    NuddcKsReleaseLock(&hot->LockLine.SpinLock, oldIrql);

    for (i = 0U; i < count; ++i) {
        KeSetEvent(events[i], IO_NO_INCREMENT, FALSE);
        ObDereferenceObjectDeferDelete(events[i]);
    }
}

/* =========================================================================
 * 12-Function Direct Bus Interface Implementation
 * ========================================================================= */

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcKsQueryCaps(
    _In_ PVOID Context,
    _Out_ PNUDDC_KS_CAPS OutCaps
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;

    PAGED_CODE();

    if (devCtx == NULL || OutCaps == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(OutCaps, sizeof(*OutCaps));

    NuddcAcquireControlLock(devCtx);

    WriteRelease(&devCtx->Ks.KsChildConnected, 1);
    NuddcKsRefreshCapsFeatureFlags(devCtx, &devCtx->Caps);

    OutCaps->AbiVersion         = NUDDC_ABI_VERSION;
    OutCaps->SupportedRatesMask = devCtx->Caps.SupportedRatesMask & NUDDC_RATE_MASK_V1_ALL;
    if (OutCaps->SupportedRatesMask == 0U) {
        OutCaps->SupportedRatesMask = NUDDC_RATE_MASK_V1_ALL;
    }
    OutCaps->Channels         = NUDDC_CHANNELS;
    OutCaps->ContainerBits    = 32U;
    OutCaps->FrameStrideBytes = NUDDC_FRAME_STRIDE_BYTES;
    OutCaps->HardwarePresent  = (ReadAcquire(&devCtx->HardwarePresent) != 0) ? 1U : 0U;
    OutCaps->DeviceInD0       = (ReadAcquire(&devCtx->DeviceInD0) != 0) ? 1U : 0U;

    NuddcReleaseControlLock(devCtx);
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID
NuddcKsNotifyChildDetaching(
    _In_ PVOID Context
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    BOOLEAN               canTalkToHw;

    PAGED_CODE();

    if (devCtx == NULL) {
        return;
    }

    NuddcAcquireControlLock(devCtx);

    WriteRelease(&devCtx->Ks.KsChildConnected, 0);
    NuddcKsRefreshCapsFeatureFlags(devCtx, &devCtx->Caps);

    if (ReadAcquire(&devCtx->ActiveStreamOwner) == NUDDC_OWNER_WASAPI) {
        canTalkToHw = (ReadAcquire(&devCtx->HardwarePresent) != 0 &&
                       ReadAcquire(&devCtx->DeviceInD0) != 0) ? TRUE : FALSE;
        NuddcStreamStopAndDrain(devCtx, canTalkToHw, FALSE, FALSE, FALSE);
    } else if (ReadAcquire(&devCtx->ActiveStreamOwner) == NUDDC_OWNER_NONE &&
               devCtx->Hot->Engine.PoolAllocated != 0U &&
               devCtx->Shm.StreamOwnerFile == NULL) {
        NuddcStreamFreePools(devCtx);
    }

    NuddcReleaseControlLock(devCtx);
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcKsOpenWaveRtStream(
    _In_ PVOID Context,
    _Out_ PVOID* OutStreamHandle
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    NTSTATUS              status = STATUS_SUCCESS;

    PAGED_CODE();

    if (devCtx == NULL || OutStreamHandle == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutStreamHandle = NULL;

    NuddcAcquireControlLock(devCtx);

    if (ReadAcquire(&devCtx->HardwarePresent) == 0 ||
        ReadAcquire(&devCtx->Ks.KsChildConnected) == 0) {
        status = STATUS_DEVICE_REMOVED;
        goto Exit;
    }

    if (devCtx->Ks.StreamOpen) {
        status = STATUS_DEVICE_BUSY;
        goto Exit;
    }

    NuddcKsOpenStreamLocked(devCtx, OutStreamHandle);

    /*
     * Note: Opening a WaveRT pin intentionally does NOT claim ActiveStreamOwner.
     * Ownership is acquired strictly on KSSTATE_RUN and released on PAUSE/STOP
     * so idle audiodg.exe pins never block ASIO playback.
     */

Exit:
    NuddcReleaseControlLock(devCtx);
    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcKsAttachWaveRtBuffer(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ const NUDDC_KS_BUFFER_DESC* BufferDesc
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    NTSTATUS              status = STATUS_SUCCESS;
    uint8_t               frameStride;
    uint32_t              bufFrames;
    uint32_t              packetFrames = 0U;

    PAGED_CODE();

    if (devCtx == NULL || BufferDesc == NULL ||
        BufferDesc->DmaMdl == NULL || BufferDesc->KernelVa == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    frameStride = (BufferDesc->FrameStrideBytes == 0U)
                ? (uint8_t)NUDDC_FRAME_STRIDE_BYTES
                : BufferDesc->FrameStrideBytes;
    if (frameStride != 4U && frameStride != 6U && frameStride != 8U) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((((ULONG_PTR)BufferDesc->KernelVa) & (PAGE_SIZE - 1)) != 0 ||
        MmGetMdlVirtualAddress(BufferDesc->DmaMdl) != BufferDesc->KernelVa) {
        return STATUS_INVALID_PARAMETER;
    }
    if (BufferDesc->ActualBytes == 0U ||
        BufferDesc->ActualBytes > NUDDC_KS_MAX_WAVERT_BYTES ||
        (BufferDesc->ActualBytes % (uint32_t)frameStride) != 0U) {
        return STATUS_INVALID_PARAMETER;
    }
    if (BufferDesc->NotificationCount > NUDDC_KS_MAX_NOTIFY_EVENTS) {
        return STATUS_INVALID_PARAMETER;
    }
    if (MmGetMdlByteCount(BufferDesc->DmaMdl) < BufferDesc->ActualBytes) {
        return STATUS_INVALID_PARAMETER;
    }

    bufFrames = BufferDesc->ActualBytes / (uint32_t)frameStride;
    if (bufFrames < 64U) {
        return STATUS_INVALID_PARAMETER;
    }
    if (BufferDesc->NotificationCount > 0U) {
        if ((bufFrames % BufferDesc->NotificationCount) != 0U) {
            return STATUS_INVALID_PARAMETER;
        }
        packetFrames = bufFrames / BufferDesc->NotificationCount;
        if (packetFrames == 0U) {
            return STATUS_INVALID_PARAMETER;
        }
    }

    NuddcAcquireControlLock(devCtx);

    if (!NuddcKsValidateHandleLocked(&devCtx->Ks, StreamHandle)) {
        status = STATUS_INVALID_HANDLE;
        goto Exit;
    }
    {
        LONG curOwner = ReadAcquire(&devCtx->ActiveStreamOwner);
        LONG curState = ReadAcquire(&devCtx->StreamState);
        if (curOwner == NUDDC_OWNER_WASAPI &&
            (curState == NUDDC_STATE_RUNNING ||
             curState == NUDDC_STATE_STOPPING ||
             curState == NUDDC_STATE_ERROR ||
             devCtx->Hot->Engine.RunningBiasActive != 0U ||
             ReadAcquire(&devCtx->Hot->DrainLine.TotalActiveUrbCount) != 0L)) {
            status = STATUS_DEVICE_BUSY;
            goto Exit;
        }
    }

    NuddcKsAttachBufferLocked(devCtx, BufferDesc, bufFrames, packetFrames, frameStride);

Exit:
    NuddcReleaseControlLock(devCtx);
    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID
NuddcKsDetachWaveRtBuffer(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    BOOLEAN               canTalkToHw;

    PAGED_CODE();

    if (devCtx == NULL) {
        return;
    }

    NuddcAcquireControlLock(devCtx);

    if (!NuddcKsValidateHandleLocked(&devCtx->Ks, StreamHandle)) {
        NuddcReleaseControlLock(devCtx);
        return;
    }

    /* Guarantee 0 in-flight URBs & 0 PartialMdl references before child frees MDLs */
    if (ReadAcquire(&devCtx->ActiveStreamOwner) == NUDDC_OWNER_WASAPI) {
        canTalkToHw = (ReadAcquire(&devCtx->HardwarePresent) != 0 &&
                       ReadAcquire(&devCtx->DeviceInD0) != 0) ? TRUE : FALSE;
        NuddcStreamStopAndDrain(devCtx, canTalkToHw, FALSE, FALSE, FALSE);
    } else if (ReadAcquire(&devCtx->ActiveStreamOwner) == NUDDC_OWNER_NONE &&
               devCtx->Hot->Engine.PoolAllocated != 0U &&
               devCtx->Shm.StreamOwnerFile == NULL) {
        NuddcStreamFreePools(devCtx);
    }

    NuddcKsResetStateWithLock(devCtx, TRUE);

    NuddcReleaseControlLock(devCtx);
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static NTSTATUS
NuddcKsRegisterNotifyEvent(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ PKEVENT NotificationEvent
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    PNUDDC_HOT_RUNTIME    hot;
    PNUDDC_KS_STATE       ks;
    NTSTATUS              status = STATUS_SUCCESS;
    uint32_t              i;
    KIRQL                 oldIrql;

    if (devCtx == NULL || NotificationEvent == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    hot = devCtx->Hot;
    ks  = &devCtx->Ks;
    NuddcKsAcquireLock(&hot->LockLine.SpinLock, &oldIrql);

    if (!NuddcKsValidateHandleLocked(ks, StreamHandle)) {
        status = STATUS_INVALID_HANDLE;
        goto Exit;
    }

    /* Deduplicate if PortCls re-registers an already tracked event */
    for (i = 0U; i < ks->NotifyEventCount; ++i) {
        if (ks->NotifyEvents[i] == NotificationEvent) {
            status = STATUS_SUCCESS;
            goto Exit;
        }
    }

    if (ks->NotifyEventCount >= NUDDC_KS_MAX_NOTIFY_EVENTS) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Exit;
    }

    ObReferenceObject(NotificationEvent);
    ks->NotifyEvents[ks->NotifyEventCount++] = NotificationEvent;

Exit:
    NuddcKsReleaseLock(&hot->LockLine.SpinLock, oldIrql);
    return status;
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static NTSTATUS
NuddcKsUnregisterNotifyEvent(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ PKEVENT NotificationEvent
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    PNUDDC_HOT_RUNTIME    hot;
    PNUDDC_KS_STATE       ks;
    PKEVENT               removed = NULL;
    NTSTATUS              status  = STATUS_NOT_FOUND;
    uint32_t              i;
    KIRQL                 oldIrql;

    if (devCtx == NULL || NotificationEvent == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    hot = devCtx->Hot;
    ks  = &devCtx->Ks;
    NuddcKsAcquireLock(&hot->LockLine.SpinLock, &oldIrql);

    if (!NuddcKsValidateHandleLocked(ks, StreamHandle)) {
        status = STATUS_INVALID_HANDLE;
        goto Exit;
    }

    for (i = 0U; i < ks->NotifyEventCount; ++i) {
        if (ks->NotifyEvents[i] == NotificationEvent) {
            removed = ks->NotifyEvents[i];
            ks->NotifyEventCount--;
            ks->NotifyEvents[i] = ks->NotifyEvents[ks->NotifyEventCount];
            ks->NotifyEvents[ks->NotifyEventCount] = NULL;
            status = STATUS_SUCCESS;
            break;
        }
    }

Exit:
    NuddcKsReleaseLock(&hot->LockLine.SpinLock, oldIrql);

    if (removed != NULL) {
        ObDereferenceObjectDeferDelete(removed);
    }
    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcKsStartWaveRtStream(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ uint32_t SampleRateHz,
    _In_ uint32_t ValidBitsPerSample
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    PNUDDC_STREAM_ENGINE  eng;
    PNUDDC_KS_STATE       ks;
    NTSTATUS              status;
    LONG                  curOwner;
    LONG                  curState;
    NUDDC_ALT_CAP         targetAlt;

    PAGED_CODE();

    if (devCtx == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((NuddcKernelSampleRateToBit(SampleRateHz) & NUDDC_RATE_MASK_V1_ALL) == 0U) {
        return STATUS_NOT_SUPPORTED;
    }
    if (ValidBitsPerSample != 32U && ValidBitsPerSample != 24U && ValidBitsPerSample != 16U) {
        return STATUS_NOT_SUPPORTED;
    }

    eng = &devCtx->Hot->Engine;
    ks  = &devCtx->Ks;

    NuddcAcquireControlLock(devCtx);

    if (ReadAcquire(&devCtx->HardwarePresent) == 0 ||
        ReadAcquire(&devCtx->DeviceInD0) == 0 ||
        ReadAcquire(&devCtx->Ks.KsChildConnected) == 0) {
        status = STATUS_DEVICE_REMOVED;
        goto Exit;
    }

    if (!NuddcKsValidateHandleLocked(ks, StreamHandle)) {
        status = STATUS_INVALID_HANDLE;
        goto Exit;
    }

    if (ks->BufferAttached == 0U || ks->WaveRtKernelVa == NULL || ks->BufferFrames == 0U) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto Exit;
    }

    if (ks->FrameStrideBytes != 4U && ks->FrameStrideBytes != 6U && ks->FrameStrideBytes != 8U) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto Exit;
    }
    if (ValidBitsPerSample > ((uint32_t)ks->FrameStrideBytes * 4U)) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto Exit;
    }

    if ((devCtx->Caps.SupportedRatesMask & NuddcKernelSampleRateToBit(SampleRateHz)) == 0U) {
        status = STATUS_NOT_SUPPORTED;
        goto Exit;
    }

    if (devCtx->DescInfo.PcmAltIndex < 0 ||
        (uint32_t)devCtx->DescInfo.PcmAltIndex >= devCtx->DescInfo.AltCapCount) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

    curOwner = ReadAcquire(&devCtx->ActiveStreamOwner);
    if (curOwner == NUDDC_OWNER_ASIO) {
        /* ASIO is actively running: strictly protect ASIO playback */
        status = STATUS_DEVICE_BUSY;
        goto Exit;
    }
    if (curOwner == NUDDC_OWNER_WASAPI &&
        ReadAcquire(&devCtx->StreamState) == NUDDC_STATE_RUNNING) {
        status = STATUS_SUCCESS;
        goto Exit;
    }

    curState = ReadAcquire(&devCtx->StreamState);
    if (curState == NUDDC_STATE_ERROR ||
        eng->RunningBiasActive != 0U) {
        NuddcStreamStopAndDrain(devCtx, TRUE, FALSE, FALSE, FALSE);
    }

    targetAlt = devCtx->DescInfo.AltCaps[devCtx->DescInfo.PcmAltIndex];

    {
        int8_t   rateSlot  = (int8_t)NuddcPacingSampleRateToSlot(SampleRateHz);
        BOOLEAN  committed = FALSE;
        uint32_t attempt;
        for (attempt = 0U; attempt < 16U; ++attempt) {
            NUDDC_LIVE_TUNING_SNAPSHOT snap;
            NUDDC_TUNING_PARAMS        tuning;
            uint16_t                   reqPreroll;
            uint32_t                   expectedGen;

            NuddcStreamLiveTuningSnapshotLocked(devCtx, &snap);
            tuning      = snap.ActiveTuning;
            reqPreroll  = snap.RequestedPrerollMs;
            expectedGen = tuning.TuningGeneration;

            if (tuning.TuningGeneration <= 1U) {
                NuddcKernelTuningInitDefaults(&tuning, SampleRateHz);
                reqPreroll = tuning.RateChangePrerollMs;
            } else {
                tuning.RateChangePrerollMs = reqPreroll;
            }
            {
                uint32_t effPacketMode = (uint32_t)snap.KsPacketMode;
                if (effPacketMode == 0U &&
                    snap.KsNotificationCount >= 2U &&
                    SampleRateHz > 0U &&
                    snap.KsBufferFrames > 0U) {
                    uint32_t periodFrames = snap.KsBufferFrames / snap.KsNotificationCount;
                    uint32_t periodMs     = (uint32_t)(((uint64_t)periodFrames * 1000ULL) / (uint64_t)SampleRateHz);
                    if (periodMs == 10U) {
                        /* M3(a): Guard Shared 10 ms streams when KSSTATE_RUN precedes SetWritePacket */
                        effPacketMode = 1U;
                    }
                }
                NuddcKernelTuningApplyClampForWasapi(
                    &tuning,
                    SampleRateHz,
                    snap.KsBufferFrames,
                    snap.KsNotificationCount,
                    effPacketMode
                );
                NuddcKernelTuningApplyZeroCopyStrideClamp(&tuning, snap.KsFrameStrideBytes);
            }

            if (NuddcStreamCommitFormatLocked(
                    devCtx,
                    FALSE,
                    expectedGen,
                    SampleRateHz,
                    rateSlot,
                    NUDDC_FMT_PCM_S32LE,
                    0U,
                    NUDDC_SILENCE_WORD_PCM,
                    &targetAlt,
                    &tuning,
                    reqPreroll,
                    0U)) {
                committed = TRUE;
                break;
            }
            YieldProcessor();
        }
        if (!committed) {
            NUDDC_LOG_WARN("NuddcKsStartWaveRtStream CAS exhausted after 16 retries");
            status = STATUS_RETRY;
            goto Exit;
        }
    }

    ks->StreamRateHz    = SampleRateHz;
    ks->StreamValidBits = ValidBitsPerSample;

    WriteRelease(&devCtx->ActiveStreamOwner, NUDDC_OWNER_WASAPI);

    status = NuddcStreamStart(devCtx);
    if (!NT_SUCCESS(status)) {
        WriteRelease(&devCtx->ActiveStreamOwner, NUDDC_OWNER_NONE);
        /* Restore unclamped idle tuning & ASIO SHM so failed WASAPI start never leaks WaveRT clamps */
        NuddcStreamReclampIdleTuning(devCtx, TRUE);
        if (devCtx->Shm.StreamOwnerFile != NULL) {
            LONG restored = devCtx->Shm.FormatConfigured ? NUDDC_STATE_READY : NUDDC_STATE_OPENED;
            WriteRelease(&devCtx->StreamState, restored);
        } else {
            WriteRelease(&devCtx->StreamState, NUDDC_STATE_CLOSED);
        }
    }

Exit:
    NuddcReleaseControlLock(devCtx);
    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID
NuddcKsStopWaveRtStream(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ BOOLEAN ResetPosition
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    BOOLEAN               canTalkToHw;

    PAGED_CODE();

    if (devCtx == NULL) {
        return;
    }

    NuddcAcquireControlLock(devCtx);

    if (!NuddcKsValidateHandleLocked(&devCtx->Ks, StreamHandle)) {
        NuddcReleaseControlLock(devCtx);
        return;
    }

    if (ReadAcquire(&devCtx->ActiveStreamOwner) == NUDDC_OWNER_WASAPI) {
        canTalkToHw = (ReadAcquire(&devCtx->HardwarePresent) != 0 &&
                       ReadAcquire(&devCtx->DeviceInD0) != 0) ? TRUE : FALSE;
        /* A4: Clean WASAPI STOP/PAUSE uses graceful 16-24 ms click-free post-roll & retains pools */
        NuddcStreamStopAndDrain(devCtx, canTalkToHw, FALSE, canTalkToHw, canTalkToHw);
    }

    /*
     * PAUSE -> RUN preservation (Skeptic #129 Sec. 2.3):
     *   ONLY bump ResetEpoch and wipe ProdLine.WriteStatePacked on STOP (ResetPosition==TRUE).
     *   On PAUSE (ResetPosition==FALSE), ValidWriteFrames/PacketModeActive survive intact.
     */
    if (ResetPosition) {
        NuddcKsResetStateWithLock(devCtx, FALSE);
    }

    NuddcReleaseControlLock(devCtx);
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID
NuddcKsCloseWaveRtStream(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    PKEVENT               eventsToDeref[NUDDC_KS_MAX_NOTIFY_EVENTS];
    uint32_t              derefCount = 0U;
    uint32_t              i;
    BOOLEAN               canTalkToHw;

    PAGED_CODE();

    if (devCtx == NULL) {
        return;
    }

    NuddcAcquireControlLock(devCtx);

    if (!NuddcKsValidateHandleLocked(&devCtx->Ks, StreamHandle)) {
        NuddcReleaseControlLock(devCtx);
        return;
    }

    if (ReadAcquire(&devCtx->ActiveStreamOwner) == NUDDC_OWNER_WASAPI) {
        canTalkToHw = (ReadAcquire(&devCtx->HardwarePresent) != 0 &&
                       ReadAcquire(&devCtx->DeviceInD0) != 0) ? TRUE : FALSE;
        NuddcStreamStopAndDrain(devCtx, canTalkToHw, FALSE, FALSE, FALSE);
    } else if (ReadAcquire(&devCtx->ActiveStreamOwner) == NUDDC_OWNER_NONE &&
               devCtx->Hot->Engine.PoolAllocated != 0U &&
               devCtx->Shm.StreamOwnerFile == NULL) {
        NuddcStreamFreePools(devCtx);
    }

    {
        BOOLEAN clearedFmt = FALSE;
        derefCount = NuddcKsCloseStreamLocked(devCtx, eventsToDeref, &clearedFmt);
        if (clearedFmt) {
            NuddcStreamReclampIdleTuning(devCtx, FALSE);
        }
    }

    NuddcReleaseControlLock(devCtx);

    for (i = 0U; i < derefCount; ++i) {
        ObDereferenceObjectDeferDelete(eventsToDeref[i]);
    }
}

/* K-OPT-4: Outlined SpinLock fallback for NuddcKsGetPosition (non-paged .text) */
static __declspec(noinline) NTSTATUS
NuddcKsGetPositionFallbackCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ PVOID StreamHandle,
    _Out_ PNUDDC_KS_POSITION OutPosition
)
{
    PNUDDC_HOT_RUNTIME hot    = DevCtx->Hot;
    PNUDDC_KS_STATE    ks     = &DevCtx->Ks;
    NTSTATUS           status = STATUS_SUCCESS;
    KIRQL              oldIrql;

    NuddcKsAcquireLock(&hot->LockLine.SpinLock, &oldIrql);

    if (!NuddcKsValidateHandleLocked(ks, StreamHandle)) {
        RtlZeroMemory(OutPosition, sizeof(*OutPosition));
        status = STATUS_INVALID_HANDLE;
    } else {
        LONG     curStreamState  = ReadAcquire(&DevCtx->StreamState);
        BOOLEAN  isWasapiRunning = (ReadAcquire(&DevCtx->ActiveStreamOwner) == NUDDC_OWNER_WASAPI &&
                                    curStreamState == NUDDC_STATE_RUNNING)
                                 ? TRUE : FALSE;
        uint32_t playCur         = ks->PlayRingCursorFrames;
        uint32_t writeCur        = isWasapiRunning ? ks->SubmitRingCursorFrames : playCur;

        if (ks->BufferFrames > 0U) {
            uint64_t stride = (ks->FrameStrideBytes != 0U)
                            ? (uint64_t)ks->FrameStrideBytes
                            : (uint64_t)NUDDC_FRAME_STRIDE_BYTES;
            OutPosition->PlayByteOffset  = (uint64_t)playCur  * stride;
            OutPosition->WriteByteOffset = (uint64_t)writeCur * stride;
        } else {
            OutPosition->PlayByteOffset  = 0ULL;
            OutPosition->WriteByteOffset = 0ULL;
        }
        OutPosition->CompletedFrames       = ks->CompletedFrames;
        OutPosition->CompletedPackets      = ks->CompletedPackets;
        OutPosition->LastCompletedQpcTicks = ks->LastCompletedQpcTicks;
        OutPosition->HardwarePresent       = (ReadAcquire(&DevCtx->HardwarePresent) != 0) ? 1U : 0U;
        OutPosition->IsRunning             = isWasapiRunning ? 1U : 0U;
        OutPosition->StreamError           = (curStreamState == NUDDC_STATE_ERROR) ? 1U : 0U;
        OutPosition->Reserved0             = 0U;
        OutPosition->Reserved1             = 0U;
    }

    NuddcKsReleaseLock(&hot->LockLine.SpinLock, oldIrql);
    return status;
}

#ifndef DBG
#pragma optimize("t", on)
#endif

/*
 * Lock-free seqlock GetPosition (CPU #2 fast path, 0 SpinLock / 0 IRQL raise).
 * K-OPT-4: Uses 8B-aligned NUDDC_KS_POS_SNAP_COPY (zero 64B stack realignment) and
 * writes all 48 output bytes directly on success (dropping redundant RtlZeroMemory).
 * Always reads HardwarePresent live so SurpriseRemoval reports removal immediately.
 */
_IRQL_requires_max_(DISPATCH_LEVEL)
static NTSTATUS
NuddcKsGetPosition(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _Out_ PNUDDC_KS_POSITION OutPosition
)
{
    PNUDDC_DEVICE_CONTEXT  devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    PNUDDC_HOT_RUNTIME     hot;
    NUDDC_KS_POS_SNAP_COPY snap;

    if (devCtx == NULL || OutPosition == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    hot = devCtx->Hot;
    if (NuddcKsReadPosSnapLockFree(hot, &snap)) {
        if (snap.StreamOpen == 0U ||
            snap.StreamToken == 0U ||
            StreamHandle == NULL ||
            (ULONG_PTR)StreamHandle != (ULONG_PTR)snap.StreamToken) {
            RtlZeroMemory(OutPosition, sizeof(*OutPosition));
            return STATUS_INVALID_HANDLE;
        }

        if (snap.BufferFrames > 0U) {
            uint64_t stride = (snap.FrameStrideBytes != 0U)
                            ? (uint64_t)snap.FrameStrideBytes
                            : (uint64_t)NUDDC_FRAME_STRIDE_BYTES;
            OutPosition->PlayByteOffset  = (uint64_t)snap.PlayRingCursorFrames  * stride;
            OutPosition->WriteByteOffset = (uint64_t)snap.WriteRingCursorFrames * stride;
        } else {
            OutPosition->PlayByteOffset  = 0ULL;
            OutPosition->WriteByteOffset = 0ULL;
        }
        OutPosition->CompletedFrames       = snap.CompletedFrames;
        OutPosition->CompletedPackets      = snap.CompletedPackets;
        OutPosition->LastCompletedQpcTicks = snap.LastCompletedQpcTicks;
        OutPosition->HardwarePresent       = (ReadAcquire(&devCtx->HardwarePresent) != 0) ? 1U : 0U;
        OutPosition->IsRunning             = snap.IsRunning;
        OutPosition->StreamError           = (ReadAcquire(&devCtx->StreamState) == NUDDC_STATE_ERROR) ? 1U : 0U;
        OutPosition->Reserved0             = 0U;
        OutPosition->Reserved1             = 0U;
        return STATUS_SUCCESS;
    }

    return NuddcKsGetPositionFallbackCold(devCtx, StreamHandle, OutPosition);
}

#ifndef DBG
#pragma optimize("", on)
#endif

/* K-OPT-4: Outlined SpinLock fallback for NuddcKsSetWritePacket (non-paged .text) */
static __declspec(noinline) NTSTATUS
NuddcKsSetWritePacketFallbackCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ PVOID StreamHandle,
    _In_ ULONG PacketNumber,
    _In_ ULONG Flags,
    _In_ ULONG EosPacketLength
)
{
    PNUDDC_HOT_RUNTIME hot    = DevCtx->Hot;
    PNUDDC_KS_STATE    ks     = &DevCtx->Ks;
    NTSTATUS           status = STATUS_SUCCESS;
    KIRQL              oldIrql;

    NuddcKsAcquireLock(&hot->LockLine.SpinLock, &oldIrql);

    if (ReadAcquire(&DevCtx->HardwarePresent) == 0) {
        status = STATUS_DEVICE_REMOVED;
        goto FallbackExit;
    }
    if (!NuddcKsValidateHandleLocked(ks, StreamHandle)) {
        status = STATUS_INVALID_HANDLE;
        goto FallbackExit;
    }
    if (ks->BufferAttached == 0U || ks->NotificationCount == 0U || ks->PacketFrames == 0U) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto FallbackExit;
    }

    {
        uint64_t donePkts = ks->CompletedPackets;
        int32_t  pktDelta = (int32_t)(PacketNumber - (uint32_t)donePkts);
        uint64_t pktNum;
        uint64_t baseFrm;
        uint64_t newValidFrames;
        uint64_t eosBit = 0ULL;
        uint64_t desired;

        if (pktDelta < 0) {
            status = STATUS_DATA_LATE_ERROR;
            goto FallbackExit;
        }
        if ((uint32_t)pktDelta >= ks->NotificationCount) {
            status = STATUS_DATA_OVERRUN;
            goto FallbackExit;
        }

        pktNum  = donePkts + (uint64_t)(uint32_t)pktDelta;
        baseFrm = pktNum * (uint64_t)ks->PacketFrames;
        if ((Flags & NUDDC_KS_WRITE_PKT_FLAG_EOS) != 0U) {
            uint32_t stride      = (ks->FrameStrideBytes != 0U)
                                 ? (uint32_t)ks->FrameStrideBytes
                                 : NUDDC_FRAME_STRIDE_BYTES;
            uint32_t packetBytes = ks->PacketFrames * stride;
            if (EosPacketLength > packetBytes) {
                status = STATUS_INVALID_PARAMETER;
                goto FallbackExit;
            }
            newValidFrames = baseFrm + (uint64_t)(EosPacketLength / stride);
            eosBit         = NUDDC_KS_WSTATE_EOS_BIT;
        } else {
            newValidFrames = baseFrm + (uint64_t)ks->PacketFrames;
        }

        {
            uint64_t curPacked = (uint64_t)ReadAcquire64(&hot->ProdLine.WriteStatePacked);
            uint16_t curEpoch  = (uint16_t)(curPacked >> NUDDC_KS_WSTATE_EPOCH_SHIFT);
            if (curEpoch == ks->ResetEpoch) {
                if ((curPacked & NUDDC_KS_WSTATE_EOS_BIT) != 0ULL) {
                    status = STATUS_INVALID_DEVICE_STATE;
                    goto FallbackExit;
                }
                if ((curPacked & NUDDC_KS_WSTATE_PKTMODE_BIT) != 0ULL &&
                    newValidFrames < (curPacked & NUDDC_KS_WSTATE_FRAMES_MASK)) {
                    status = STATUS_DATA_LATE_ERROR;
                    goto FallbackExit;
                }
            }
        }

        desired = (((uint64_t)ks->ResetEpoch) << NUDDC_KS_WSTATE_EPOCH_SHIFT) |
                  NUDDC_KS_WSTATE_PKTMODE_BIT |
                  eosBit |
                  (newValidFrames & NUDDC_KS_WSTATE_FRAMES_MASK);
        (void)InterlockedExchange64(&hot->ProdLine.WriteStatePacked, (LONG64)desired);
    }

FallbackExit:
    NuddcKsReleaseLock(&hot->LockLine.SpinLock, oldIrql);
    return status;
}

#ifndef DBG
#pragma optimize("t", on)
#endif

/*
 * Lock-free epoch-checked 64-bit CAS SetWritePacket (CPU #2 fast path).
 * Reads PosSnap via seqlock into 8B-aligned NUDDC_KS_POS_SNAP_COPY (zero 64B stack
 * realignment) and updates ProdLine.WriteStatePacked via CAS matching snap.ResetEpoch.
 */
_IRQL_requires_max_(DISPATCH_LEVEL)
static NTSTATUS
NuddcKsSetWritePacket(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ ULONG PacketNumber,
    _In_ ULONG Flags,
    _In_ ULONG EosPacketLength
)
{
    PNUDDC_DEVICE_CONTEXT  devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    PNUDDC_HOT_RUNTIME     hot;
    NUDDC_KS_POS_SNAP_COPY snap;
    uint32_t               outerTry;

    if (devCtx == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (ReadAcquire(&devCtx->HardwarePresent) == 0) {
        return STATUS_DEVICE_REMOVED;
    }

    hot = devCtx->Hot;

    for (outerTry = 0U; outerTry < 2U; ++outerTry) {
        uint64_t donePkts;
        int32_t  pktDelta;
        uint64_t pktNum;
        uint64_t baseFrm;
        uint64_t newValidFrames;
        uint64_t eosBit = 0ULL;
        uint64_t desired;
        uint32_t casTry;
        BOOLEAN  epochChanged = FALSE;

        if (!NuddcKsReadPosSnapLockFree(hot, &snap)) {
            break; /* Fall back to SpinLock */
        }

        if (snap.StreamOpen == 0U ||
            snap.StreamToken == 0U ||
            StreamHandle == NULL ||
            (ULONG_PTR)StreamHandle != (ULONG_PTR)snap.StreamToken) {
            return STATUS_INVALID_HANDLE;
        }
        if (snap.BufferAttached == 0U ||
            snap.NotificationCount == 0U ||
            snap.PacketFrames == 0U) {
            return STATUS_INVALID_DEVICE_STATE;
        }

        donePkts = snap.CompletedPackets;
        pktDelta = (int32_t)(PacketNumber - (uint32_t)donePkts);
        if (pktDelta < 0) {
            return STATUS_DATA_LATE_ERROR;
        }
        if ((uint32_t)pktDelta >= (uint32_t)snap.NotificationCount) {
            return STATUS_DATA_OVERRUN;
        }

        pktNum  = donePkts + (uint64_t)(uint32_t)pktDelta;
        baseFrm = pktNum * (uint64_t)snap.PacketFrames;
        if ((Flags & NUDDC_KS_WRITE_PKT_FLAG_EOS) != 0U) {
            uint32_t stride      = (snap.FrameStrideBytes != 0U)
                                 ? (uint32_t)snap.FrameStrideBytes
                                 : NUDDC_FRAME_STRIDE_BYTES;
            uint32_t packetBytes = snap.PacketFrames * stride;
            if (EosPacketLength > packetBytes) {
                return STATUS_INVALID_PARAMETER;
            }
            newValidFrames = baseFrm + (uint64_t)(EosPacketLength / stride);
            eosBit         = NUDDC_KS_WSTATE_EOS_BIT;
        } else {
            newValidFrames = baseFrm + (uint64_t)snap.PacketFrames;
        }

        desired = (((uint64_t)snap.ResetEpoch) << NUDDC_KS_WSTATE_EPOCH_SHIFT) |
                  NUDDC_KS_WSTATE_PKTMODE_BIT |
                  eosBit |
                  (newValidFrames & NUDDC_KS_WSTATE_FRAMES_MASK);

        for (casTry = 0U; casTry < 16U; ++casTry) {
            LONG64   curPacked = ReadAcquire64(&hot->ProdLine.WriteStatePacked);
            uint64_t curVal    = (uint64_t)curPacked;
            uint16_t curEpoch  = (uint16_t)(curVal >> NUDDC_KS_WSTATE_EPOCH_SHIFT);

            if (curEpoch != snap.ResetEpoch) {
                epochChanged = TRUE;
                break;
            }
            if ((curVal & NUDDC_KS_WSTATE_EOS_BIT) != 0ULL) {
                return STATUS_INVALID_DEVICE_STATE;
            }
            if ((curVal & NUDDC_KS_WSTATE_PKTMODE_BIT) != 0ULL &&
                newValidFrames < (curVal & NUDDC_KS_WSTATE_FRAMES_MASK)) {
                return STATUS_DATA_LATE_ERROR;
            }
            if (InterlockedCompareExchange64(
                    &hot->ProdLine.WriteStatePacked,
                    (LONG64)desired,
                    curPacked) == curPacked) {
                return STATUS_SUCCESS;
            }
            YieldProcessor();
        }

        if (!epochChanged) {
            break; /* CAS contended; fall back to SpinLock */
        }
    }

    return NuddcKsSetWritePacketFallbackCold(
        devCtx,
        StreamHandle,
        PacketNumber,
        Flags,
        EosPacketLength
    );
}

#ifndef DBG
#pragma optimize("", on)
#endif
