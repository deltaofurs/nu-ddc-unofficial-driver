/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * ks_bus.c - Static child PDO enumeration (NUDDC_ENUM\VID_20B1&PID_3066&KS)
 * gated by Hardware Key EnableWasapiChild (0=Direct Mode, 1=Hybrid Mode) and
 * direct 13-function kernel bus interface (GUID_NUDDC_KS_BUS_INTERFACE).
 *
 * - All lifetime/hardware control methods serialize on DevCtx->ControlLock.
 * - Hot GetPosition reads 64B PosSnap lock-free via seqlock (16 retries, SpinLock fallback).
 * - Hot SetWritePacket updates 64B ProdLine.WriteStatePacked lock-free via epoch-checked
 *   64-bit CAS (zero SpinLock contention with the xHCI DPC).
 * - PAUSE (ResetPosition==FALSE) strictly preserves ResetEpoch & ProdLine.WriteStatePacked so
 *   PAUSE->RUN and pre-RUN SetWritePacket packets survive intact.
 * - Parent WDFDEVICE is real-referenced via InterfaceReference/InterfaceDereference
 *   so DevCtx cannot be freed until nuddc_ks.sys completes IRP_MN_REMOVE_DEVICE.
 */
#include "precomp.h"
#include "trace.h"
#include "ks_bus.h"
#include "stream_engine.h"
#include "stream_logic.h"

/* Forward declarations for 13-entry bus interface table (exact SAL IRQL match) */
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
_IRQL_requires_max_(DISPATCH_LEVEL)
static VOID     NuddcKsSignalNotifyEventsCallback(_In_ PVOID Context, _In_ PVOID StreamHandle);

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

static __forceinline BOOLEAN
NuddcKsValidateHandleLocked(
    _In_ const NUDDC_KS_STATE* Ks,
    _In_opt_ PVOID StreamHandle
)
{
    if (!Ks->StreamOpen || Ks->StreamToken == 0U || StreamHandle == NULL) {
        return FALSE;
    }
    return ((ULONG_PTR)StreamHandle == (ULONG_PTR)Ks->StreamToken) ? TRUE : FALSE;
}

/*
 * Natural-alignment (8B) stack copy of hot PosSnap fields, avoiding
 * 64B dynamic stack realignment (and rsp, -64) in hot GetPosition/SetWritePacket.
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
    uint8_t  StreamFaulted;
} NUDDC_KS_POS_SNAP_COPY, *PNUDDC_KS_POS_SNAP_COPY;

/* Direct PosSnap copy while caller holds LockLine.SpinLock (zero retry loop, C6101 clean) */
static __forceinline void
NuddcKsCopyPosSnapLocked(
    _In_  const NUDDC_HOT_RUNTIME* Hot,
    _Out_ PNUDDC_KS_POS_SNAP_COPY OutSnap
)
{
    const NUDDC_KS_POS_SNAPSHOT* snap = &Hot->PosSnap;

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
    OutSnap->StreamFaulted         = snap->StreamFaulted;
}

/*
 * Lock-free seqlock reader for 64B PosSnap (hot GetPosition & SetWritePacket).
 * Enforces mandatory compiler barrier BEFORE closing Seq read.
 * TA-T1-4: Placed in .text$05wasapi2 (strictly inside Page 2 with GetPosition/SetWritePacket).
 */
#pragma code_seg(".text$05wasapi2")
#ifndef DBG
#pragma optimize("t", on)
#endif
_Success_(return != FALSE)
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
        OutSnap->StreamFaulted         = snap->StreamFaulted;

        _ReadWriteBarrier();
        s2 = ReadAcquire(&Hot->PosSnap.Seq);
        if (s1 == s2) {
            return TRUE;
        }
        YieldProcessor();
    }

    return FALSE;
}
#ifndef DBG
#pragma optimize("", on)
#endif
#pragma code_seg()

/*
 * TA-T1-4: 5-field dynamic PosSnap seqlock publish (.text$04wasapi1).
 * Preloads all 5 dynamic fields into GPRs BEFORE opening odd Seq (0 DevCtx->Ks loads inside
 * odd window, ~85% shorter contention window, unsigned Seq arithmetic -> 0 signed-overflow UB).
 * Caller MUST hold DevCtx->Hot->LockLine.SpinLock with StreamState == NUDDC_STATE_RUNNING
 * (all static fields including StreamFaulted==0 were seeded by full NuddcKsPublishPosSnapLocked
 * before URB submission; non-RUNNING/error paths use full NuddcKsPublishPosSnapLocked).
 */
#pragma code_seg(".text$04wasapi1")
#ifndef DBG
#pragma optimize("t", on)
#endif
_Use_decl_annotations_
__declspec(noinline) void
NuddcKsPublishPosSnapDynamicLocked(
    PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PNUDDC_KS_POS_SNAPSHOT snap       = &DevCtx->Hot->PosSnap;
    const NUDDC_KS_STATE*  ks         = &DevCtx->Ks;
    uint64_t               compFrames = ks->CompletedFrames;
    uint64_t               compPkts   = ks->CompletedPackets;
    uint64_t               lastQpc    = ks->LastCompletedQpcTicks;
    uint32_t               playCur    = ks->PlayRingCursorFrames;
    uint32_t               writeCur   = ks->SubmitRingCursorFrames;
    ULONG                  seq        = (ULONG)ReadNoFence(&snap->Seq);
    LONG                   oddSeq     = (LONG)(seq + 1UL);
    LONG                   evenSeq    = (LONG)(seq + 2UL);

    NT_ASSERT(snap->IsRunning == 1U &&
              snap->StreamOpen == 1U &&
              snap->BufferAttached == 1U &&
              snap->StreamFaulted == 0U &&
              snap->StreamToken == ks->StreamToken);

    WriteNoFence(&snap->Seq, oddSeq);
    _ReadWriteBarrier();

    snap->CompletedFrames       = compFrames;
    snap->CompletedPackets      = compPkts;
    snap->LastCompletedQpcTicks = lastQpc;
    snap->PlayRingCursorFrames  = playCur;
    snap->WriteRingCursorFrames = writeCur;

    _ReadWriteBarrier();
    WriteRelease(&snap->Seq, evenSeq);
}
#ifndef DBG
#pragma optimize("", on)
#endif
#pragma code_seg()

/*
 * Publish consistent 64B WASAPI PosSnap cache line for lock-free audio-thread readers.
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
    ULONG                  seq  = (ULONG)ReadNoFence(&snap->Seq);
    uint32_t               playCur;
    uint32_t               writeCur;

    playCur  = ks->PlayRingCursorFrames;
    writeCur = IsRunning ? ks->SubmitRingCursorFrames : playCur;

    WriteNoFence(&snap->Seq, (LONG)(seq + 1UL));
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
    snap->StreamFaulted         = ks->StreamFaulted;

    _ReadWriteBarrier();
    WriteRelease(&snap->Seq, (LONG)(seq + 2UL));
}

/*
 * Reset WaveRT positions, bump ResetEpoch, and atomically reset ProdLine.WriteStatePacked
 * to (epoch << 48). Caller MUST hold DevCtx->Hot->LockLine.SpinLock and MUST follow with
 * NuddcKsPublishPosSnapLocked(DevCtx, FALSE).
 *
 * Called ONLY on Open / Attach / Detach / STOP(Reset) / Close -- NEVER on PAUSE!
 */
_IRQL_requires_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcKsResetPositionsLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PNUDDC_KS_STATE ks = &DevCtx->Ks;
    uint64_t        resetPacked;

    ks->ResetEpoch++;
    ks->StreamFaulted          = 0U;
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
_IRQL_requires_(DISPATCH_LEVEL)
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
    ks->BufferFrames       = 0U;
    ks->NotificationCount  = 0U;
    ks->PacketFrames       = 0U;
    ks->FrameStrideBytes   = (uint8_t)NUDDC_FRAME_STRIDE_BYTES;
    NuddcKsResetPositionsLocked(DevCtx);
    NuddcKsPublishPosSnapLocked(DevCtx, FALSE);
}

#define NUDDC_KS_RESET_POS_ONLY    0U
#define NUDDC_KS_RESET_CLEAR_BUF   1U
#define NUDDC_KS_RESET_OPEN_STREAM 2U
#define NUDDC_KS_RESET_CLEAR_FAULT 3U

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcKsResetStateWithLock(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint8_t Mode,
    _Outptr_opt_result_maybenull_ PVOID* OutStreamHandle
)
{
    PNUDDC_HOT_RUNTIME hot = DevCtx->Hot;
    KIRQL              oldIrql;

    if (OutStreamHandle != NULL) {
        *OutStreamHandle = NULL;
    }

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (Mode == NUDDC_KS_RESET_OPEN_STREAM) {
        DevCtx->Ks.StreamToken++;
        if (DevCtx->Ks.StreamToken == 0U) {
            DevCtx->Ks.StreamToken = 1U;
        }
        DevCtx->Ks.StreamOpen = TRUE;
        NuddcKsClearBufferAndResetLocked(DevCtx);
        if (OutStreamHandle != NULL) {
            *OutStreamHandle = (PVOID)(ULONG_PTR)DevCtx->Ks.StreamToken;
        }
    } else if (Mode == NUDDC_KS_RESET_CLEAR_BUF) {
        NuddcKsClearBufferAndResetLocked(DevCtx);
    } else if (Mode == NUDDC_KS_RESET_CLEAR_FAULT) {
        if (DevCtx->Ks.StreamFaulted != 0U) {
            DevCtx->Ks.StreamFaulted = 0U;
            NuddcKsPublishPosSnapLocked(DevCtx, FALSE);
        }
    } else {
        NuddcKsResetPositionsLocked(DevCtx);
        NuddcKsPublishPosSnapLocked(DevCtx, FALSE);
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

_IRQL_requires_max_(DISPATCH_LEVEL)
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

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) uint32_t
NuddcKsCloseStreamLocked(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _Out_writes_to_(NUDDC_KS_MAX_NOTIFY_EVENTS, return) PKEVENT* EventsToDeref,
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
        if (DevCtx->Ks.NotifyEvents[i] != NULL && derefCount < NUDDC_KS_MAX_NOTIFY_EVENTS) {
            EventsToDeref[derefCount++] = DevCtx->Ks.NotifyEvents[i];
            DevCtx->Ks.NotifyEvents[i]  = NULL;
        }
    }
    DevCtx->Ks.NotifyEventCount = 0U;
    DevCtx->Ks.StreamOpen       = FALSE;
    if (DevCtx->Shm.StreamOwnerFile == NULL &&
        ReadAcquire(&DevCtx->ActiveStreamOwner) == NUDDC_OWNER_NONE) {
        PNUDDC_STREAM_ENGINE eng = &hot->Engine;
        eng->SampleRateHz   = 0U;
        eng->FormatTag      = NUDDC_FMT_NONE;
        eng->ActiveRateSlot = -1;
        clearedFmt          = TRUE;
    }
    NuddcClearResidualErrorIfIdle(DevCtx, FALSE);
    NuddcKsClearBufferAndResetLocked(DevCtx);
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);

    *OutClearedFormat = clearedFmt;
    return derefCount;
}

/* =========================================================================
 * Interface Reference / Dereference (real WDFDEVICE lifetime pin)
 * ========================================================================= */

/* Empty NUL-terminated string in .rdata (0 FNODOBFM in .text; satisfies _In_z_ PCCH) */
static const CHAR kNuddcKsEmptyRefFile[1] = { '\0' };

static VOID
NuddcKsBusInterfaceRef(
    _In_ PVOID Context
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    if (devCtx != NULL && devCtx->Device != NULL) {
        WdfObjectReferenceActual(devCtx->Device, NULL, __LINE__, kNuddcKsEmptyRefFile);
    }
}

static VOID
NuddcKsBusInterfaceDeref(
    _In_ PVOID Context
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    if (devCtx != NULL && devCtx->Device != NULL) {
        WdfObjectDereferenceActual(devCtx->Device, NULL, __LINE__, kNuddcKsEmptyRefFile);
    }
}

/* =========================================================================
 * Static Child PDO Enumeration (EnableWasapiChild Registry Gate)
 * ========================================================================= */

/* Static const strings & bus interface template (eliminates runtime stack copies & XMM/GS in PAGE) */
static const UNICODE_STRING kValEnableWasapi = RTL_CONSTANT_STRING(L"EnableWasapiChild");
static const UNICODE_STRING kChildDeviceId   = RTL_CONSTANT_STRING(NUDDC_KS_CHILD_DEVICE_ID);
static const UNICODE_STRING kChildHardwareId = RTL_CONSTANT_STRING(NUDDC_KS_CHILD_HARDWARE_ID);
static const UNICODE_STRING kChildInstanceId = RTL_CONSTANT_STRING(NUDDC_KS_CHILD_INSTANCE_ID);
static const UNICODE_STRING kChildDeviceDesc = RTL_CONSTANT_STRING(L"WATERFALL NU-DDC Audio (WaveRT)");
static const UNICODE_STRING kChildDeviceLoc  = RTL_CONSTANT_STRING(L"WATERFALL NU-DDC USB Bus");

static const NUDDC_KS_BUS_INTERFACE kBusIfTemplate = {
    {
        sizeof(NUDDC_KS_BUS_INTERFACE),
        NUDDC_KS_BUS_INTERFACE_VERSION,
        NULL,
        NuddcKsBusInterfaceRef,
        NuddcKsBusInterfaceDeref
    },
    NuddcKsQueryCaps,
    NuddcKsNotifyChildDetaching,
    NuddcKsOpenWaveRtStream,
    NuddcKsAttachWaveRtBuffer,
    NuddcKsDetachWaveRtBuffer,
    NuddcKsRegisterNotifyEvent,
    NuddcKsUnregisterNotifyEvent,
    NuddcKsStartWaveRtStream,
    NuddcKsStopWaveRtStream,
    NuddcKsCloseWaveRtStream,
    NuddcKsGetPosition,
    NuddcKsSetWritePacket,
    NuddcKsSignalNotifyEventsCallback
};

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

    PAGED_CODE();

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
        status = WdfRegistryQueryULong(hKey, &kValEnableWasapi, &enableWasapi);
        if (!NT_SUCCESS(status)) {
            enableWasapi = 0UL; /* Fail-safe to Direct Mode when value is absent */
        }
        WdfRegistryClose(hKey);
        hKey = NULL;
    } else {
        enableWasapi = 0UL;
    }

    if (enableWasapi == 0UL) {
        NUDDC_LOG_INFO("EnableWasapiChild=0: Direct Mode (zero child PDO)");
        return STATUS_SUCCESS;
    }

    pdoInit = WdfPdoInitAllocate(DevCtx->Device);
    if (pdoInit == NULL) {
        NUDDC_LOG_ERR("WdfPdoInitAllocate failed");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfDeviceInitSetDeviceType(pdoInit, FILE_DEVICE_KS);

    status = WdfPdoInitAssignDeviceID(pdoInit, &kChildDeviceId);
    if (!NT_SUCCESS(status)) {
        goto FailInit;
    }

    status = WdfPdoInitAddHardwareID(pdoInit, &kChildHardwareId);
    if (!NT_SUCCESS(status)) {
        goto FailInit;
    }

    status = WdfPdoInitAssignInstanceID(pdoInit, &kChildInstanceId);
    if (!NT_SUCCESS(status)) {
        goto FailInit;
    }

    status = WdfPdoInitAddDeviceText(pdoInit, &kChildDeviceDesc, &kChildDeviceLoc, 0x0409);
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

    NuddcCopyMemScalar(&busIf, &kBusIfTemplate, sizeof(busIf));
    busIf.InterfaceHeader.Context = DevCtx;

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
 * TA-T1-4: Placed in .text$04wasapi1 (Page 2) with 0 jump tables / 0 lfence.
 * ========================================================================= */

C_ASSERT(NUDDC_KS_MAX_NOTIFY_EVENTS == 8U);
C_ASSERT(FIELD_OFFSET(NUDDC_WAVERT_EVENT_PACK, E7) == (7U * sizeof(PKEVENT)));

#pragma code_seg(".text$04wasapi1")
#ifndef DBG
#pragma optimize("t", on)
#endif
_Use_decl_annotations_
__declspec(noinline) void
NuddcCaptureWaveRtEventsLocked(
    PNUDDC_KS_STATE Ks,
    NUDDC_WAVERT_EVENT_PACK* Pack
)
{
    PKEVENT* dst   = &Pack->E0;
    uint32_t limit = Ks->NotifyEventCount;
    uint32_t i;

    if (limit > NUDDC_KS_MAX_NOTIFY_EVENTS) {
        limit = NUDDC_KS_MAX_NOTIFY_EVENTS;
    }
    for (i = 0U; i < limit; ++i) {
        PKEVENT ev = Ks->NotifyEvents[i & 7U];
        if (ev != NULL && Pack->Count < NUDDC_KS_MAX_NOTIFY_EVENTS) {
            ObReferenceObject(ev);
            dst[Pack->Count & 7U] = ev;
            Pack->Count++;
        }
    }
}

_Use_decl_annotations_
__declspec(noinline) void
NuddcSignalWaveRtEventPack(
    const NUDDC_WAVERT_EVENT_PACK* Pack
)
{
    const PKEVENT* src = &Pack->E0;
    uint32_t       cnt = Pack->Count;
    uint32_t       i;

    if (cnt > NUDDC_KS_MAX_NOTIFY_EVENTS) {
        cnt = NUDDC_KS_MAX_NOTIFY_EVENTS;
    }
    for (i = 0U; i < cnt; ++i) {
        PKEVENT ev = src[i & 7U];
        if (ev != NULL) {
            KeSetEvent(ev, IO_NO_INCREMENT, FALSE);
            ObDereferenceObjectDeferDelete(ev);
        }
    }
}
#ifndef DBG
#pragma optimize("", on)
#endif
#pragma code_seg()

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcKsSignalNotifyEventsInternal(
    _In_     PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_opt_ PVOID RequiredStreamHandle
)
{
    PNUDDC_HOT_RUNTIME      hot;
    NUDDC_WAVERT_EVENT_PACK pack;
    KIRQL                   oldIrql;

    if (DevCtx == NULL || DevCtx->Hot == NULL) {
        return;
    }

    hot        = DevCtx->Hot;
    pack.Count = 0U;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (RequiredStreamHandle == NULL ||
        NuddcKsValidateHandleLocked(&DevCtx->Ks, RequiredStreamHandle)) {
        NuddcCaptureWaveRtEventsLocked(&DevCtx->Ks, &pack);
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);

    if (pack.Count > 0U) {
        NuddcSignalWaveRtEventPack(&pack);
    }
}

_IRQL_requires_max_(DISPATCH_LEVEL)
__declspec(noinline) void
NuddcKsSignalAllNotifyEvents(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    NuddcKsSignalNotifyEventsInternal(DevCtx, NULL);
}

/* =========================================================================
 * 13-Function Direct Bus Interface Implementation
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

    if (OutCaps == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    NuddcZeroMemScalar(OutCaps, sizeof(*OutCaps));

    if (devCtx == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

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

    if (OutStreamHandle == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutStreamHandle = NULL;
    if (devCtx == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    NuddcAcquireControlLock(devCtx);

    if (!NuddcCleanupAsyncErrorIfStaleLocked(devCtx, FALSE) ||
        ReadAcquire(&devCtx->Ks.KsChildConnected) == 0) {
        status = STATUS_DEVICE_REMOVED;
        goto Exit;
    }

    if (devCtx->Ks.StreamOpen ||
        ReadAcquire(&devCtx->ActiveStreamOwner) == NUDDC_OWNER_ASIO) {
        status = STATUS_DEVICE_BUSY;
        goto Exit;
    }

    NuddcKsResetStateWithLock(devCtx, NUDDC_KS_RESET_OPEN_STREAM, OutStreamHandle);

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
    if (!NuddcCleanupAsyncErrorIfStaleLocked(devCtx, FALSE) ||
        ReadAcquire(&devCtx->Ks.KsChildConnected) == 0) {
        status = STATUS_DEVICE_REMOVED;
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

    NuddcKsResetStateWithLock(devCtx, NUDDC_KS_RESET_CLEAR_BUF, NULL);

    NuddcReleaseControlLock(devCtx);
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) NTSTATUS
NuddcKsUpdateNotifyEvent(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ PKEVENT NotificationEvent,
    _In_ BOOLEAN Register
)
{
    PNUDDC_DEVICE_CONTEXT devCtx  = (PNUDDC_DEVICE_CONTEXT)Context;
    PNUDDC_HOT_RUNTIME    hot;
    PNUDDC_KS_STATE       ks;
    PKEVENT               removed = NULL;
    NTSTATUS              status;
    uint32_t              i;
    KIRQL                 oldIrql;

    if (devCtx == NULL || NotificationEvent == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    hot = devCtx->Hot;
    ks  = &devCtx->Ks;
    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);

    if (!NuddcKsValidateHandleLocked(ks, StreamHandle)) {
        status = STATUS_INVALID_HANDLE;
    } else {
        uint32_t count = ks->NotifyEventCount;
        for (i = 0U; i < count; ++i) {
            if (ks->NotifyEvents[i] == NotificationEvent) {
                break;
            }
        }
        if (Register) {
            if (i < count) {
                status = STATUS_SUCCESS;
            } else if (count >= NUDDC_KS_MAX_NOTIFY_EVENTS) {
                status = STATUS_INSUFFICIENT_RESOURCES;
            } else {
                ObReferenceObject(NotificationEvent);
                ks->NotifyEvents[count] = NotificationEvent;
                ks->NotifyEventCount    = count + 1U;
                status                  = STATUS_SUCCESS;
            }
        } else if (i < count) {
            removed = ks->NotifyEvents[i];
            count--;
            ks->NotifyEvents[i]     = ks->NotifyEvents[count];
            ks->NotifyEvents[count] = NULL;
            ks->NotifyEventCount    = count;
            status                  = STATUS_SUCCESS;
        } else {
            status = STATUS_NOT_FOUND;
        }
    }

    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);

    if (removed != NULL) {
        ObDereferenceObjectDeferDelete(removed);
    }
    return status;
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static NTSTATUS
NuddcKsRegisterNotifyEvent(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ PKEVENT NotificationEvent
)
{
    return NuddcKsUpdateNotifyEvent(Context, StreamHandle, NotificationEvent, TRUE);
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static NTSTATUS
NuddcKsUnregisterNotifyEvent(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _In_ PKEVENT NotificationEvent
)
{
    return NuddcKsUpdateNotifyEvent(Context, StreamHandle, NotificationEvent, FALSE);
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
    uint32_t              rateBit;

    PAGED_CODE();

    if (devCtx == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    rateBit = NuddcKernelSampleRateToBit(SampleRateHz);
    if ((rateBit & NUDDC_RATE_MASK_V1_ALL) == 0U) {
        return STATUS_NOT_SUPPORTED;
    }
    if (ValidBitsPerSample != 32U && ValidBitsPerSample != 24U && ValidBitsPerSample != 16U) {
        return STATUS_NOT_SUPPORTED;
    }

    eng = &devCtx->Hot->Engine;
    ks  = &devCtx->Ks;

    NuddcAcquireControlLock(devCtx);

    if (!NuddcCleanupAsyncErrorIfStaleLocked(devCtx, TRUE) ||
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

    if ((devCtx->Caps.SupportedRatesMask & rateBit) == 0U) {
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
            reqPreroll  = snap.Cas.RequestedPrerollMs;
            expectedGen = tuning.TuningGeneration;

            if (tuning.TuningGeneration <= 1U) {
                NuddcKernelTuningInitDefaults(&tuning, SampleRateHz);
                reqPreroll = tuning.RateChangePrerollMs;
            } else {
                tuning.RateChangePrerollMs = reqPreroll;
            }
            NuddcKernelClampTuningForSession(
                &tuning,
                SampleRateHz,
                TRUE,
                snap.Cas.KsBufferFrames,
                snap.Cas.KsNotificationCount,
                snap.Cas.KsPacketMode,
                snap.Cas.KsFrameStrideBytes
            );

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
    /*
     * Item 7 (Path A): Do NOT signal WaveRT notification events on start failure.
     * On S3 resume, child OnPowerResumeLocked() publishes WriteRelease(&m_ResumeFailed, 1L)
     * first and then invokes SignalNotifyEvents explicitly.
     */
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
        /* Clean WASAPI STOP/PAUSE uses graceful 16 ms click-free post-roll & retains pools */
        NuddcStreamStopAndDrain(devCtx, canTalkToHw, FALSE, canTalkToHw, canTalkToHw);
    } else {
        NuddcClearResidualErrorIfIdle(devCtx, FALSE);
    }

    /*
     * PAUSE -> RUN preservation:
     *   ONLY bump ResetEpoch and wipe ProdLine.WriteStatePacked on STOP (ResetPosition==TRUE).
     *   On PAUSE (ResetPosition==FALSE), ValidWriteFrames/PacketModeActive survive intact
     *   while any latched StreamFaulted is cleared without bumping PosSnap.Seq on healthy PAUSE.
     */
    if (ResetPosition) {
        NuddcKsResetStateWithLock(devCtx, NUDDC_KS_RESET_POS_ONLY, NULL);
    } else {
        NuddcKsResetStateWithLock(devCtx, NUDDC_KS_RESET_CLEAR_FAULT, NULL);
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

    for (i = 0U; i < derefCount && i < NUDDC_KS_MAX_NOTIFY_EVENTS; ++i) {
        if (eventsToDeref[i] != NULL) {
            ObDereferenceObjectDeferDelete(eventsToDeref[i]);
        }
    }
}

/* Outlined SpinLock snapshot fallback (PosSnap is always kept in sync under SpinLock) */
_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcKsReadPosSnapLockedCold(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _Out_ PNUDDC_KS_POS_SNAP_COPY OutSnap
)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&DevCtx->Hot->LockLine.SpinLock, &oldIrql);
    NuddcKsCopyPosSnapLocked(DevCtx->Hot, OutSnap);
    KeReleaseSpinLock(&DevCtx->Hot->LockLine.SpinLock, oldIrql);
}

/*
 * Lock-free seqlock GetPosition (audio-thread fast path, 0 SpinLock / 0 IRQL raise / 0 XMM).
 * Uses 8B-aligned NUDDC_KS_POS_SNAP_COPY (zero 64B stack realignment) and
 * writes all 48 output bytes directly on success (dropping redundant RtlZeroMemory).
 * Always reads HardwarePresent live so SurpriseRemoval reports removal immediately.
 */
#pragma code_seg(".text$05wasapi2")
#ifndef DBG
#pragma optimize("t", on)
#endif
_IRQL_requires_max_(DISPATCH_LEVEL)
static NTSTATUS
NuddcKsGetPosition(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle,
    _Out_ PNUDDC_KS_POSITION OutPosition
)
{
    PNUDDC_DEVICE_CONTEXT  devCtx = (PNUDDC_DEVICE_CONTEXT)Context;
    NUDDC_KS_POS_SNAP_COPY snap;

    if (OutPosition == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (devCtx == NULL) {
        NuddcZeroMemScalar(OutPosition, sizeof(*OutPosition));
        return STATUS_INVALID_PARAMETER;
    }

    if (!NuddcKsReadPosSnapLockFree(devCtx->Hot, &snap)) {
        NuddcKsReadPosSnapLockedCold(devCtx, &snap);
    }

    if (snap.StreamOpen == 0U ||
        snap.StreamToken == 0U ||
        StreamHandle == NULL ||
        (ULONG_PTR)StreamHandle != (ULONG_PTR)snap.StreamToken) {
        NuddcZeroMemScalar(OutPosition, sizeof(*OutPosition));
        return STATUS_INVALID_HANDLE;
    }

    if (snap.BufferFrames > 0U) {
        /* PosSnap and locked snapshot always supply a non-zero FrameStrideBytes (4/6/8) */
        uint64_t stride = (uint64_t)snap.FrameStrideBytes;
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
    OutPosition->StreamError           = (snap.StreamFaulted != 0U) ? 1U : 0U;
    OutPosition->Reserved0             = 0U;
    OutPosition->Reserved1             = 0U;
    return STATUS_SUCCESS;
}

/*
 * Shared 0-DIV WaveRT SetWritePacket validation & packed-state builder (stride strictly in {4, 6, 8}).
 * Deduplicates fast path and SpinLock fallback while eliminating hardware `div` from hot audio path.
 */
_Success_(return >= 0)
static __declspec(noinline) NTSTATUS
NuddcKsValidateAndPackWritePacket(
    _In_  const NUDDC_KS_POS_SNAP_COPY* Snap,
    _In_  PVOID    StreamHandle,
    _In_  ULONG    PacketNumber,
    _In_  ULONG    Flags,
    _In_  ULONG    EosPacketLength,
    _Out_ uint64_t* OutNewValidFrames,
    _Out_ uint64_t* OutDesiredPacked
)
{
    int32_t  pktDelta;
    uint64_t baseFrm;
    uint64_t newValidFrames;
    uint64_t eosBit = 0ULL;

    if (Snap->StreamOpen == 0U ||
        Snap->StreamToken == 0U ||
        StreamHandle == NULL ||
        (ULONG_PTR)StreamHandle != (ULONG_PTR)Snap->StreamToken) {
        return STATUS_INVALID_HANDLE;
    }
    if (Snap->StreamFaulted != 0U) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    if (Snap->BufferAttached == 0U ||
        Snap->NotificationCount == 0U ||
        Snap->PacketFrames == 0U) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    pktDelta = (int32_t)(PacketNumber - (uint32_t)Snap->CompletedPackets);
    if (pktDelta < 0) {
        return STATUS_DATA_LATE_ERROR;
    }
    if ((uint32_t)pktDelta >= (uint32_t)Snap->NotificationCount) {
        return STATUS_DATA_OVERRUN;
    }

    baseFrm = (Snap->CompletedPackets + (uint64_t)(uint32_t)pktDelta) * (uint64_t)Snap->PacketFrames;

    if ((Flags & NUDDC_KS_WRITE_PKT_FLAG_EOS) != 0U) {
        uint32_t stride      = (uint32_t)Snap->FrameStrideBytes;
        uint32_t packetBytes = Snap->PacketFrames * stride;
        uint32_t eosFrames;

        if (EosPacketLength > packetBytes) {
            return STATUS_INVALID_PARAMETER;
        }
        if (stride == 8U) {
            eosFrames = EosPacketLength >> 3;
        } else if (stride == 4U) {
            eosFrames = EosPacketLength >> 2;
        } else {
            /* stride == 6U: exact floor(x / 6) for all uint32_t via multiply-high */
            eosFrames = (uint32_t)(((uint64_t)EosPacketLength * 0xAAAAAAABULL) >> 34);
        }
        newValidFrames = baseFrm + (uint64_t)eosFrames;
        eosBit         = NUDDC_KS_WSTATE_EOS_BIT;
    } else {
        newValidFrames = baseFrm + (uint64_t)Snap->PacketFrames;
    }

    *OutNewValidFrames = newValidFrames;
    *OutDesiredPacked  = (((uint64_t)Snap->ResetEpoch) << NUDDC_KS_WSTATE_EPOCH_SHIFT) |
                         NUDDC_KS_WSTATE_PKTMODE_BIT |
                         eosBit |
                         (newValidFrames & NUDDC_KS_WSTATE_FRAMES_MASK);
    return STATUS_SUCCESS;
}
#ifndef DBG
#pragma optimize("", on)
#endif
#pragma code_seg()

/* Shared epoch-matched WriteStatePacked monotonicity/EOS guard */
static __forceinline NTSTATUS
NuddcKsCheckWriteStateVal(
    _In_ uint64_t CurVal,
    _In_ uint64_t NewValidFrames
)
{
    if ((CurVal & NUDDC_KS_WSTATE_EOS_BIT) != 0ULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if ((CurVal & NUDDC_KS_WSTATE_PKTMODE_BIT) != 0ULL &&
        NewValidFrames < (CurVal & NUDDC_KS_WSTATE_FRAMES_MASK)) {
        return STATUS_DATA_LATE_ERROR;
    }
    return STATUS_SUCCESS;
}

/* Outlined SpinLock fallback for NuddcKsSetWritePacket (non-paged .text) */
_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) NTSTATUS
NuddcKsSetWritePacketFallbackCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ PVOID StreamHandle,
    _In_ ULONG PacketNumber,
    _In_ ULONG Flags,
    _In_ ULONG EosPacketLength
)
{
    PNUDDC_HOT_RUNTIME     hot            = DevCtx->Hot;
    NUDDC_KS_POS_SNAP_COPY snap;
    uint64_t               newValidFrames = 0ULL;
    uint64_t               desired        = 0ULL;
    NTSTATUS               status;
    KIRQL                  oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);

    if (ReadAcquire(&DevCtx->HardwarePresent) == 0) {
        status = STATUS_DEVICE_REMOVED;
        goto FallbackExit;
    }

    NuddcKsCopyPosSnapLocked(hot, &snap);

    status = NuddcKsValidateAndPackWritePacket(
        &snap,
        StreamHandle,
        PacketNumber,
        Flags,
        EosPacketLength,
        &newValidFrames,
        &desired
    );
    if (!NT_SUCCESS(status)) {
        goto FallbackExit;
    }

    {
        uint64_t curVal = (uint64_t)ReadAcquire64(&hot->ProdLine.WriteStatePacked);
        if ((uint16_t)(curVal >> NUDDC_KS_WSTATE_EPOCH_SHIFT) == snap.ResetEpoch) {
            status = NuddcKsCheckWriteStateVal(curVal, newValidFrames);
            if (!NT_SUCCESS(status)) {
                goto FallbackExit;
            }
        }
        (void)InterlockedExchange64(&hot->ProdLine.WriteStatePacked, (LONG64)desired);
    }

FallbackExit:
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
    return status;
}

/*
 * Lock-free epoch-checked 64-bit CAS SetWritePacket (audio-thread fast path, 0 DIV).
 * Reads PosSnap via seqlock into 8B-aligned NUDDC_KS_POS_SNAP_COPY (zero 64B stack
 * realignment) and updates ProdLine.WriteStatePacked via CAS matching snap.ResetEpoch.
 * Zero array/pointer indexing controlled by untrusted indices -> spectre(nomitigation)
 * eliminates 2 spurious cold-exit /Qspectre lfence instructions so Pages 0..2 stay 0 lfence.
 */
#pragma code_seg(".text$05wasapi2")
#ifndef DBG
#pragma optimize("t", on)
#endif
_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(spectre(nomitigation)) NTSTATUS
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
        uint64_t newValidFrames = 0ULL;
        uint64_t desired        = 0ULL;
        uint32_t casTry;
        BOOLEAN  epochChanged = FALSE;
        NTSTATUS calcStatus;

        if (!NuddcKsReadPosSnapLockFree(hot, &snap)) {
            break; /* Fall back to SpinLock */
        }

        calcStatus = NuddcKsValidateAndPackWritePacket(
            &snap,
            StreamHandle,
            PacketNumber,
            Flags,
            EosPacketLength,
            &newValidFrames,
            &desired
        );
        if (!NT_SUCCESS(calcStatus)) {
            return calcStatus;
        }

        for (casTry = 0U; casTry < 16U; ++casTry) {
            LONG64   curPacked = ReadAcquire64(&hot->ProdLine.WriteStatePacked);
            uint64_t curVal    = (uint64_t)curPacked;
            NTSTATUS chkStatus;

            if ((uint16_t)(curVal >> NUDDC_KS_WSTATE_EPOCH_SHIFT) != snap.ResetEpoch) {
                epochChanged = TRUE;
                break;
            }
            chkStatus = NuddcKsCheckWriteStateVal(curVal, newValidFrames);
            if (!NT_SUCCESS(chkStatus)) {
                return chkStatus;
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
#pragma code_seg()

/*
 * Cold child-driven WaveRT notification wakeup (Item 7 Path A):
 * Invoked by nuddc_ks.sys OnPowerResumeLocked() strictly AFTER publishing
 * WriteRelease(&m_ResumeFailed, 1L) so woken WASAPI clients never race with
 * stale m_ResumeFailed==0 and re-enter permanent WaitForSingleObject.
 */
_IRQL_requires_max_(DISPATCH_LEVEL)
static VOID
NuddcKsSignalNotifyEventsCallback(
    _In_ PVOID Context,
    _In_ PVOID StreamHandle
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = (PNUDDC_DEVICE_CONTEXT)Context;

    if (devCtx == NULL || StreamHandle == NULL) {
        return;
    }

    NuddcKsSignalNotifyEventsInternal(devCtx, StreamHandle);
}
