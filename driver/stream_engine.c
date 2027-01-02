/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * stream_engine.c - High-purity Isochronous OUT (EP 0x01) + Feedback IN (EP 0x81)
 * KMDF 1.31 streaming engine:
 *   - Runtime 64B-aligned hot state (DevCtx->Hot) with branchless ZcStartFrames[6]
 *   - 100% Zero-Copy Partial-MDL + Chained Partial-MDL wraparound (URB_FUNCTION_ISOCH_TRANSFER_USING_CHAINED_MDL)
 *   - 32-bit xHCI <4 GB contiguous DMA preference (OUT fallback DmaBufs + single 4KB FB page)
 *   - Mandatory 16 ms Feedback deduplication (62.5 Hz) + Sparse 1-pkt OUT-end coalesced FB IN
 *     with 3-way auto-fallback and live UrbMs re-phase
 *   - Per-rate converged crystal ppm seed cache + rate-change-only digital-zero pre-roll
 *   - 16 ms (128-pkt) Isoch OUT URB support (<=192 kHz)
 *   - TimingSeq seqlock + lock-free WASAPI PosSnap publish + OUT dispatch before KeSetEvent
 *   - Single merged AtDpcLevel SpinLock per OUT and FB completion, IoGetRemainingStackSize guard
 */
#include "precomp.h"
#include "trace.h"
#include "stream_engine.h"
#include "stream_logic.h"
#include "shm_ring.h"
#include "ks_bus.h"
#include "uac2_ctrl.h"

static const ULONG kOutPacketsPerVariant[NUDDC_URB_SIZE_VARIANTS] = {
    8UL,   /*  1 ms */
    16UL,  /*  2 ms */
    32UL,  /*  4 ms */
    64UL,  /*  8 ms */
    128UL  /* 16 ms (<= 192 kHz; pairs 1:1 with 16 ms Sparse FB IN) */
};

static const ULONG kFbPacketsPerVariant[NUDDC_FB_SIZE_VARIANTS] = {
    4UL,   /*  4 ms (250.0 Hz, >= 705.6 kHz) */
    8UL,   /*  8 ms (125.0 Hz) */
    16UL   /* 16 ms ( 62.5 Hz, default <= 384.0 kHz) */
};

/* Stack-local OUT preparation plan produced inside SpinLock and dispatched outside SpinLock (64B, 0 arrays) */
typedef struct _NUDDC_OUT_SUBMIT_PLAN {
    PNUDDC_OUT_URB_SLOT Slot;
    PMDL                ShmDmaMdl;
    uint32_t            ZeroCopyByteOffset;
    uint32_t            UrbMs;
    uint32_t            NumPackets;
    uint32_t            PoolIdx;
    uint32_t            TotalFrames;
    uint32_t            TotalBytes;
    uint32_t            FirstBytes;
    uint32_t            SecondBytes;
    uint32_t            StartFrame;
    ULONG               TransferFlags;
    uint8_t             UseZeroCopy;
    uint8_t             UseChainedMdl;
    uint8_t             IsPreroll;
    uint8_t             IsPostroll;
    uint8_t             Valid;
    uint8_t             Reserved0;
    uint8_t             Reserved1;
    uint8_t             Reserved2;
} NUDDC_OUT_SUBMIT_PLAN;
C_ASSERT(sizeof(NUDDC_OUT_SUBMIT_PLAN) == 64);

/* Stack-local FB preparation plan produced inside SpinLock and dispatched outside SpinLock (32B, 0 arrays) */
typedef struct _NUDDC_FB_SUBMIT_PLAN {
    PNUDDC_FB_URB_SLOT Slot;
    uint32_t           FbMs;
    uint32_t           NumPackets;
    uint32_t           PoolIdx;
    uint32_t           StartFrame;
    ULONG              TransferFlags;
    uint8_t            UseSparse1Pkt;
    uint8_t            Valid;
    uint8_t            Reserved0;
    uint8_t            Reserved1;
} NUDDC_FB_SUBMIT_PLAN;
C_ASSERT(sizeof(NUDDC_FB_SUBMIT_PLAN) == 32);

/*
 * Scalar bit-packed PrepFlags for NuddcPrepareOutSlotLocked (eliminates 3 stack args;
 * never pass a stack-allocated parameter struct pointer on the hot DPC path):
 *   bits[15:0] : CompletedPresentedFrames (768 kHz * 16 ms = 12,288 <= 65,535; 0 = skip TimingSeq)
 *   bit [16]   : ForceAsap
 *   bit [17]   : HasCurBusFrame
 */
#define NUDDC_PREP_PRESENTED_MASK   0x0000FFFFU
#define NUDDC_PREP_FLAG_FORCE_ASAP  0x00010000U
#define NUDDC_PREP_FLAG_HAS_BUS_FRM 0x00020000U
C_ASSERT(((768000ULL * 16ULL * 102ULL) / 100000ULL) <= NUDDC_PREP_PRESENTED_MASK);
C_ASSERT(sizeof(((PNUDDC_OUT_URB_SLOT)0)->SubmittedFrames) == sizeof(uint16_t));
C_ASSERT((8UL << 4) == 128UL);

#define NUDDC_COPY_FLAG_MUTE_ALL      0x01U
#define NUDDC_COPY_FLAG_SUPPRESS_XRUN 0x02U

#define NUDDC_OUT_ERR_STOP_STREAM     0x01U
#define NUDDC_OUT_ERR_FORCE_ASAP      0x02U

#define NUDDC_POSTROLL_SUBMIT         0x01U
#define NUDDC_POSTROLL_ABORTED        0x02U

#define NUDDC_FB_ERR_CTX_WAS_SPARSE    0x01U
#define NUDDC_FB_ERR_CTX_LOW_STACK     0x02U

#define NUDDC_DISPATCH_SENT            0x01U
#define NUDDC_DISPATCH_CHAINED_INVALID 0x02U

#define NUDDC_RECOVER_RELEASE_REF      0x01U
#define NUDDC_RECOVER_WAKE_WAVERT      0x02U

#define NUDDC_STOP_FLAG_RETURN_ALT0    0x01U
#define NUDDC_STOP_FLAG_MARK_ERROR     0x02U
#define NUDDC_STOP_FLAG_GRACEFUL       0x04U
#define NUDDC_STOP_FLAG_KEEP_POOLS     0x08U
#define NUDDC_STOP_FLAG_FOR_SUSPEND    0x10U
#define NUDDC_STOP_FLAG_SUPPRESS_WAKE  0x20U

/* Forward declarations */
static EVT_WDF_REQUEST_COMPLETION_ROUTINE NuddcOutUrbCompletion;
static EVT_WDF_REQUEST_COMPLETION_ROUTINE NuddcFbUrbCompletion;

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcStreamResetPoolsForIdleReuse(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcCalcPoolGeometry(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _Out_ uint8_t*  OutSlots,
    _Out_ uint8_t*  OutVariants,
    _Out_ uint8_t*  OutMaxUrbMs,
    _Out_ uint32_t* OutBufBytes,
    _Out_ uint8_t*  FbVariants,
    _Out_ uint8_t*  FbMaxUrbMs,
    _Out_ uint32_t* FbBufBytes,
    _Out_ uint32_t* FbPktStride
);

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcStreamAllocPools(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcFinalizeTuningStatusForUser(
    _Inout_ NUDDC_TUNING_PARAMS* Tuning,
    _In_ BOOLEAN ChainedMdlsSupported,
    _In_ LONG StreamState,
    _In_ uint8_t FbSparseActive,
    _In_ uint8_t FbSparseFallbackLatched,
    _In_ uint8_t ActiveZeroCopyAllowed,
    _In_ uint8_t ChainedMdlFallbackLatched,
    _In_ uint8_t PpmCacheHit,
    _In_ uint8_t CrystalLocked,
    _In_ uint8_t EffectiveActiveShiftK,
    _In_ uint8_t TelemLeaseActive
);

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcStreamStopAndDrainInternal(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t StopFlags
);

static __declspec(noinline) void
NuddcCaptureFirstDpcCoreLockedCold(
    _In_ PNUDDC_STREAM_ENGINE Eng
);

/*
 * Single non-paged cold .text helper syncing derived CL6/CL8 engine flags
 * (EffectiveTelemFull + TA-T2-3 EffectiveOutPoolIdx) across all 8 write/clamp/reset sites
 * plus telemetry leases without duplicating bsr+clamp logic in .text or PAGE.
 * Caller holds SpinLock (or runs in single-threaded EvtDeviceAdd).
 */
__declspec(noinline) void
NuddcRefreshEngineDerivedFlagsLocked(
    _Inout_ PNUDDC_STREAM_ENGINE Eng
)
{
    Eng->EffectiveTelemFull =
        (Eng->ActiveTuning.TelemetryMode == NUDDC_TELEM_FULL ||
         Eng->TelemetryLeaseCount > 0U) ? 1U : 0U;
    Eng->EffectiveOutPoolIdx = NuddcResolveEffectiveOutPoolIdx(
        Eng->ActiveTuning.EffectiveUrbMs,
        Eng->PoolOutVariants
    );
}

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN
NuddcQueryPersistedBlobFromKey(
    _In_  WDFKEY Key,
    _Out_ NUDDC_PERSISTED_TUNING_V1* OutBlob
);

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN
NuddcAssignPersistedBlobToKey(
    _In_ WDFKEY Key,
    _In_ const NUDDC_PERSISTED_TUNING_V1* Blob
);

_IRQL_requires_(PASSIVE_LEVEL)
static PVOID
NuddcAllocContigPreferredBuf(
    _In_  SIZE_T Bytes,
    _In_  LONGLONG BoundaryBytes,
    _Out_ uint8_t* OutIsContig,
    _Out_ uint8_t* OutIsBelow4GB
);

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcInitOutSlotUrbs(
    _Inout_ PNUDDC_OUT_URB_SLOT Slot,
    _In_    uint32_t OutVarCount,
    _In_    USBD_PIPE_HANDLE OutPipeHandle,
    _In_    BOOLEAN InitStaticFields
);

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcInitFbSlotUrbs(
    _Inout_ PNUDDC_FB_URB_SLOT Slot,
    _In_    uint32_t FbVarCount,
    _In_    USBD_PIPE_HANDLE FbPipeHandle,
    _In_    uint32_t FbPktStride,
    _In_    BOOLEAN InitStaticFields
);

_IRQL_requires_(PASSIVE_LEVEL)
_Success_(return != FALSE)
static BOOLEAN
NuddcTryLoadPersistedFromKey(
    _In_  WDFKEY Key,
    _Out_ NUDDC_TUNING_PARAMS* OutLoaded,
    _Out_ uint16_t* OutPreroll
);

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcTrySavePersistedToDeviceKey(
    _In_    WDFDEVICE Device,
    _In_    ULONG DeviceInstanceKeyType,
    _In_    const NUDDC_PERSISTED_TUNING_V1* Blob,
    _Inout_ PBOOLEAN InOutAnySaved
);

_IRQL_requires_(PASSIVE_LEVEL)
_Success_(return >= 0)
static NTSTATUS
NuddcCreateIsochUrb(
    _In_                          PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_                          ULONG NumPackets,
    _Outptr_result_nullonfailure_ WDFMEMORY* OutMem,
    _Outptr_result_nullonfailure_ PURB* OutUrb
);

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcKernelPackPersistedV1(
    _In_  const NUDDC_TUNING_PARAMS* Src,
    _In_  uint16_t RequestedPrerollMs,
    _Out_ NUDDC_PERSISTED_TUNING_V1* OutBlob
);

_IRQL_requires_(PASSIVE_LEVEL)
_Success_(return >= 0)
static NTSTATUS
NuddcAllocMdlAndBuild(
    _In_  PVOID Buf,
    _In_  ULONG Bytes,
    _Outptr_result_nullonfailure_ PMDL* OutMdl
);

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcResetOutSlotState(
    _In_ PNUDDC_HOT_RUNTIME Hot,
    _In_ uint32_t SlotIdx
);

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcResetFbSlotState(
    _Inout_ PNUDDC_FB_URB_SLOT Slot
);

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcStreamPersistTuningIfChanged(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, NuddcAllocContigPreferredBuf)
#pragma alloc_text(PAGE, NuddcCreateIsochUrb)
#pragma alloc_text(PAGE, NuddcInitOutSlotUrbs)
#pragma alloc_text(PAGE, NuddcInitFbSlotUrbs)
#pragma alloc_text(PAGE, NuddcAllocMdlAndBuild)
#pragma alloc_text(PAGE, NuddcResetOutSlotState)
#pragma alloc_text(PAGE, NuddcResetFbSlotState)
#pragma alloc_text(PAGE, NuddcStreamFreePools)
#pragma alloc_text(PAGE, NuddcStreamResetPoolsForIdleReuse)
#pragma alloc_text(PAGE, NuddcCalcPoolGeometry)
#pragma alloc_text(PAGE, NuddcStreamAllocPools)
#pragma alloc_text(PAGE, NuddcStreamStart)
#pragma alloc_text(PAGE, NuddcStreamStopAndDrainInternal)
#pragma alloc_text(PAGE, NuddcStreamStopAndDrain)
#pragma alloc_text(PAGE, NuddcStreamSuspendAndDrain)
#pragma alloc_text(PAGE, NuddcStreamSetTelemetryLease)
#pragma alloc_text(PAGE, NuddcStreamReclampIdleTuning)
#pragma alloc_text(PAGE, NuddcFinalizeTuningStatusForUser)
#pragma alloc_text(PAGE, NuddcQueryPersistedBlobFromKey)
#pragma alloc_text(PAGE, NuddcAssignPersistedBlobToKey)
#pragma alloc_text(PAGE, NuddcTryLoadPersistedFromKey)
#pragma alloc_text(PAGE, NuddcTrySavePersistedToDeviceKey)
#pragma alloc_text(PAGE, NuddcKernelPackPersistedV1)
#pragma alloc_text(PAGE, NuddcStreamLoadPersistedTuning)
#pragma alloc_text(PAGE, NuddcStreamPersistTuningIfChanged)
#pragma alloc_text(PAGE, NuddcStreamApplyLiveTuning)
#pragma alloc_text(PAGE, NuddcStreamGetStats)
#pragma alloc_text(PAGE, NuddcStreamGetAsioInfo)
#pragma alloc_text(PAGE, NuddcKernelSampleRateToBit)
#pragma alloc_text(PAGE, NuddcKernelTuningInitDefaults)
#pragma alloc_text(PAGE, NuddcKernelTuningApplyClamp)
#pragma alloc_text(PAGE, NuddcKernelTuningApplyClampForWasapi)
#pragma alloc_text(PAGE, NuddcKernelTuningApplyZeroCopyStrideClamp)
#pragma alloc_text(PAGE, NuddcKernelResolveWasapiEffPacketMode)
#pragma alloc_text(PAGE, NuddcKernelClampTuningForSession)
#endif

static __declspec(noinline) BOOLEAN
NuddcMemEqualCold(
    _In_reads_bytes_(Bytes) const void* A,
    _In_reads_bytes_(Bytes) const void* B,
    _In_ SIZE_T Bytes
)
{
    const uint8_t* pa = (const uint8_t*)A;
    const uint8_t* pb = (const uint8_t*)B;
    SIZE_T         i;

    for (i = 0U; i < Bytes; ++i) {
        if (pa[i] != pb[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

/* Refresh CL0 ActiveUrbMem/ActiveUrbPtr only on cold first-use or live UrbMs variant change */
static __declspec(noinline) PURB
NuddcOutSlotRefreshActiveUrbCold(
    _Inout_ PNUDDC_OUT_URB_SLOT Slot,
    _In_    uint32_t PoolIdx
)
{
    WDFMEMORY mem;
    PURB      ptr;

    if (PoolIdx >= NUDDC_URB_SIZE_VARIANTS) {
        Slot->ActiveUrbMem   = NULL;
        Slot->ActiveUrbPtr   = NULL;
        Slot->ActiveUrbValid = 0U;
        return NULL;
    }

    mem = Slot->Urb[PoolIdx].Mem;
    ptr = Slot->Urb[PoolIdx].Ptr;

    Slot->ActiveUrbMem    = mem;
    Slot->ActiveUrbPtr    = ptr;
    Slot->PoolIdxInFlight = (uint8_t)PoolIdx;
    Slot->ActiveUrbValid  = (mem != NULL && ptr != NULL) ? 1U : 0U;
    return (Slot->ActiveUrbValid != 0U) ? ptr : NULL;
}

/* Outlined cold stack-remaining check invoked ONLY if >=4 nested synchronous completions occur */
static __declspec(noinline) BOOLEAN
NuddcCheckLowStackCold(
    void
)
{
    return (IoGetRemainingStackSize() < NUDDC_MIN_REMAINING_STACK_BYTES) ? TRUE : FALSE;
}

/* Outlined cold SimpleChunk packet filler (keeps hot 1st-order Delta-Sigma loop tiny) */
static __declspec(noinline) uint32_t
NuddcPacingFillIsochSimpleChunkCold(
    _Inout_ NUDDC_PACING_STATE* S,
    _In_    uint32_t NumPackets,
    _Out_writes_(NumPackets) USBD_ISO_PACKET_DESCRIPTOR* Pkts
)
{
    uint64_t acc         = S->PhaseAcc32_32 + (S->Rate32_32 * (uint64_t)NumPackets);
    uint32_t totalTarget = (uint32_t)(acc >> 32);
    uint32_t maxF        = S->MaxFramesPerMicroframe;
    uint32_t base;
    uint32_t rem;
    uint32_t room;
    uint32_t fullTail    = 0U;
    uint32_t partAdd     = 0U;
    uint32_t fullStart;
    uint32_t partIdx;
    uint32_t byteOffset  = 0U;
    uint32_t total       = 0U;
    uint32_t i;

    S->PhaseAcc32_32 = acc & 0xFFFFFFFFULL;

    base = totalTarget / NumPackets;
    rem  = totalTarget % NumPackets;
    if (base >= maxF) {
        base = maxF;
        rem  = 0U;
    }

    room = maxF - base;
    if (rem > 0U && room > 0U) {
        uint32_t maxExtra = room * NumPackets;
        if (rem > maxExtra) {
            rem = maxExtra;
        }
        fullTail = rem / room;
        partAdd  = rem % room;
    }
    fullStart = NumPackets - fullTail;
    partIdx   = (partAdd > 0U && fullStart > 0U) ? (fullStart - 1U) : NumPackets;

    for (i = 0U; i < NumPackets; ++i) {
        uint32_t n = base;
        if (i >= fullStart) {
            n = maxF;
        } else if (i == partIdx) {
            n = base + partAdd;
        }
        Pkts[i].Offset = byteOffset;
        Pkts[i].Length = 0UL;
        Pkts[i].Status = 0;
        total      += n;
        byteOffset += n * NUDDC_FRAME_STRIDE_BYTES;
    }
    return total;
}

/* Outlined /O1 Infra-Pace Blk16 packet filler (exact 128-pkt / 16 ms URB, 0 mul, 0 div) */
#pragma code_seg(".text$01hot")
static __declspec(noinline) uint32_t
NuddcPacingFillIsochInfraBlk16Cold(
    _Inout_ NUDDC_PACING_STATE* S,
    _Out_writes_(128) USBD_ISO_PACKET_DESCRIPTOR* Pkts
)
{
    uint64_t acc         = S->PhaseAcc32_32 + (S->Rate32_32 << 7);
    uint32_t totalTarget = (uint32_t)(acc >> 32);
    uint32_t maxF        = S->MaxFramesPerMicroframe;
    uint32_t base        = totalTarget >> 7;
    uint32_t M           = totalTarget & 127U;
    uint32_t start;
    uint32_t end;
    uint32_t byteOffset  = 0U;
    uint32_t i;

    S->PhaseAcc32_32 = acc & 0xFFFFFFFFULL;

    if (base >= maxF) {
        base = maxF;
        M    = 0U;
    }
    start = (128U - M) >> 1;
    end   = start + M;

    /* i in [start, end) -> base + 1 frames, else base frames (0 mul, 0 div) */
    for (i = 0U; i < 128U; ++i) {
        uint32_t n = (i >= start && i < end) ? (base + 1U) : base;
        Pkts[i].Offset = byteOffset;
        Pkts[i].Length = 0UL;
        Pkts[i].Status = 0;
        byteOffset += n * NUDDC_FRAME_STRIDE_BYTES;
    }
    return (base << 7) + M;
}

/*
 * Single-pass direct Isoch OUT packet filler (compiled strictly /Ot for tight 128-pkt loop):
 * writes Offset/Length/Status straight into slot->UrbPtr[poolIdx]->IsoPacket[] with zero
 * intermediate stack array. Bit-for-bit identical to NuddcPacingFillUrbPackets.
 */
#ifndef DBG
#pragma optimize("t", on)
#endif
_Success_(return > 0U)
static __declspec(noinline) uint32_t
NuddcPacingFillIsochUrbPackets(
    _Inout_ NUDDC_PACING_STATE* S,
    _In_    uint32_t PacingMode,
    _In_    uint32_t NumPackets,
    _Out_writes_(NumPackets) USBD_ISO_PACKET_DESCRIPTOR* Pkts
)
{
    uint32_t i;
    uint32_t byteOffset = 0U;
    uint32_t maxF;
    uint64_t acc;
    uint64_t rate;

    C_ASSERT(NUDDC_FRAME_STRIDE_BYTES == 8U);

    if (S == NULL || Pkts == NULL || NumPackets == 0U) {
        return 0U;
    }
    if (PacingMode != NUDDC_PACING_DELTA_SIGMA_1ST) {
        if (PacingMode == NUDDC_PACING_SIMPLE_CHUNK) {
            return NuddcPacingFillIsochSimpleChunkCold(S, NumPackets, Pkts);
        }
        if (PacingMode == NUDDC_PACING_INFRA_BLK16 && NumPackets == 128U) {
            return NuddcPacingFillIsochInfraBlk16Cold(S, Pkts);
        }
    }

    maxF = S->MaxFramesPerMicroframe;
    acc  = S->PhaseAcc32_32;
    rate = S->Rate32_32;

    for (i = 0U; i < NumPackets; ++i) {
        uint32_t n;
        acc += rate;
        n    = (uint32_t)(acc >> 32);
        acc &= 0xFFFFFFFFULL;
        if (n > maxF) {
            n = maxF;
        }
        Pkts[i].Offset = byteOffset;
        Pkts[i].Length = 0UL;
        Pkts[i].Status = 0;
        byteOffset += n << 3;
    }
    S->PhaseAcc32_32 = acc;
    return byteOffset >> 3;
}
#ifndef DBG
#pragma optimize("", on)
#endif
#pragma code_seg()

/* =========================================================================
 * Force-Inlined Hot Helpers: Adaptive Lock, Drain Ref, Cleanup, SafeRead
 * ========================================================================= */

static __forceinline NUDDC_SHM_HEADER*
NuddcGetActiveAsioHdrLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    if (ReadAcquire(&DevCtx->ActiveStreamOwner) == NUDDC_OWNER_ASIO) {
        return (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa;
    }
    return NULL;
}

#pragma warning(push)
#pragma warning(disable : 28157 28158 28167)
_IRQL_requires_max_(DISPATCH_LEVEL)
_IRQL_raises_(DISPATCH_LEVEL)
_At_(*OldIrql, _IRQL_saves_)
static __forceinline BOOLEAN
NuddcAcquireEngineLock(
    _Inout_ PKSPIN_LOCK Lock,
    _Out_ PKIRQL OldIrql
)
{
    if (KeGetCurrentIrql() == DISPATCH_LEVEL) {
        KeAcquireSpinLockAtDpcLevel(Lock);
        *OldIrql = DISPATCH_LEVEL;
        return TRUE;
    }
    KeAcquireSpinLock(Lock, OldIrql);
    return FALSE;
}

_IRQL_requires_(DISPATCH_LEVEL)
static __forceinline void
NuddcReleaseEngineLock(
    _Inout_ PKSPIN_LOCK Lock,
    _In_ BOOLEAN AtDpc,
    _In_ _IRQL_restores_ KIRQL OldIrql
)
{
    if (AtDpc) {
        KeReleaseSpinLockFromDpcLevel(Lock);
    } else {
        KeReleaseSpinLock(Lock, OldIrql);
    }
}
#pragma warning(pop)

static __forceinline void
NuddcReleaseActiveUrbRef(
    _In_ PNUDDC_HOT_RUNTIME Hot
)
{
    if (InterlockedDecrement(&Hot->DrainLine.TotalActiveUrbCount) == 0) {
        KeSetEvent(&Hot->Engine.AllUrbsDrainedEvent, IO_NO_INCREMENT, FALSE);
    }
}

/* Batch release of execution pin + retired slot ref(s) in a single LOCK XADD */
static __forceinline void
NuddcReleaseActiveUrbRefs(
    _In_ PNUDDC_HOT_RUNTIME Hot,
    _In_ uint32_t Count
)
{
    if (Count > 0U &&
        InterlockedAdd(&Hot->DrainLine.TotalActiveUrbCount, -(LONG)Count) == 0) {
        KeSetEvent(&Hot->Engine.AllUrbsDrainedEvent, IO_NO_INCREMENT, FALSE);
    }
}

static __declspec(noinline) BOOLEAN
NuddcIsChainedMdlRejectStatus(
    _In_ NTSTATUS IoStatus,
    _In_ USBD_STATUS UrbStatus
)
{
    return (IoStatus == STATUS_INVALID_PARAMETER ||
            IoStatus == STATUS_NOT_SUPPORTED ||
            UrbStatus == USBD_STATUS_INVALID_PARAMETER ||
            UrbStatus == USBD_STATUS_NOT_SUPPORTED ||
            UrbStatus == USBD_STATUS_INVALID_URB_FUNCTION) ? TRUE : FALSE;
}

static __declspec(noinline) BOOLEAN
NuddcIsFatalUsbIoStatus(
    _In_ NTSTATUS Status
)
{
    switch (Status) {
    case STATUS_DEVICE_NOT_CONNECTED:
    case STATUS_NO_SUCH_DEVICE:
    case STATUS_CANCELLED:
    case STATUS_DELETE_PENDING:
    case STATUS_DEVICE_REMOVED:
    case STATUS_DEVICE_DOES_NOT_EXIST:
    case STATUS_FILE_CLOSED:
    case STATUS_INVALID_DEVICE_REQUEST:
    case STATUS_INVALID_DEVICE_STATE:
    case STATUS_PORT_DISCONNECTED:
        return TRUE;
    default:
        return FALSE;
    }
}

/*
 * Unlink PartialMdl->Next BEFORE MmPrepareMdlForReuse on EVERY exit path
 * to prevent MDL list corruption / Verifier Bug Checks (0x40 / 0x50).
 */
#pragma code_seg(".text$01hot")
static __declspec(noinline) void
NuddcCleanupPartialMdls(
    _In_ PNUDDC_OUT_URB_SLOT Slot,
    _In_ BOOLEAN WasChained
)
{
    if (Slot->PartialMdl != NULL) {
        Slot->PartialMdl->Next = NULL;
        MmPrepareMdlForReuse(Slot->PartialMdl);
    }
    if (WasChained && Slot->PartialMdl2 != NULL) {
        Slot->PartialMdl2->Next = NULL;
        MmPrepareMdlForReuse(Slot->PartialMdl2);
    }
}
#pragma code_seg()

/* Fill buffer with repeated 32-bit silence words (PCM=0x00000000, DSD=0x69696969; 0 XMM, 0 rep) */
static __declspec(noinline) void
NuddcFillSilenceFrames(
    _Out_writes_bytes_(FrameCount * NUDDC_FRAME_STRIDE_BYTES) PVOID Dst,
    _In_ uint32_t FrameCount,
    _In_ uint32_t SilenceWord
)
{
    if (FrameCount == 0U) {
        return;
    }
    if (SilenceWord == 0U) {
        NuddcZeroMemScalar(Dst, (SIZE_T)FrameCount * NUDDC_FRAME_STRIDE_BYTES);
    } else {
        volatile uint32_t* p     = (volatile uint32_t*)Dst;
        uint32_t           words = FrameCount * 2U; /* 2ch * 32-bit */
        uint32_t           i;
        for (i = 0U; i < words; ++i) {
            p[i] = SilenceWord;
        }
    }
}

/*
 * TA-T2-2: Branchless single-cache-line SafeReadFrameIndex computation across all 6 OUT slots.
 * Inactive / non-ZC slots hold ~0ULL so 6 CMOVB comparisons touch 1 L1 line (48B)
 * instead of scanning 6 x 192B OutSlots[]. Advances Eng->SafeReadFrameIndex monotonically
 * under Hot->LockLine.SpinLock and returns TRUE (with *OutSafeRead set) iff advanced so
 * caller writes Hdr->Consumer.ReadFrameIndex strictly INSIDE the odd..even TimingSeq window.
 */
#pragma code_seg(".text$01hot")
static __declspec(noinline) BOOLEAN
NuddcAdvanceSafeReadLocked(
    _In_ PNUDDC_HOT_RUNTIME Hot,
    _Out_ uint64_t* OutSafeRead
)
{
    PNUDDC_STREAM_ENGINE eng = &Hot->Engine;

    return (NuddcComputeSafeReadAdvance(
        eng->SubmittedFrameIndex,
        Hot->ZcLine.ZcStartFrames,
        &eng->SafeReadFrameIndex,
        OutSafeRead) != 0) ? TRUE : FALSE;
}
#pragma code_seg()

/* Shared cold helper: release/reset one OUT slot and decrement ActiveOutCount under SpinLock */
static __declspec(noinline) void
NuddcResetOutSlotLocked(
    _In_ PNUDDC_HOT_RUNTIME Hot,
    _In_ PNUDDC_OUT_URB_SLOT Slot
)
{
    PNUDDC_STREAM_ENGINE eng = &Hot->Engine;

    Slot->UsedZeroCopy                         = 0U;
    Slot->UsedChainedMdl                       = 0U;
    Slot->UsedPreroll                          = 0U;
    Slot->UsedPostroll                         = 0U;
    Slot->UsedExplicitFrame                    = 0U;
    Slot->UrbMsInFlight                        = 0U;
    Hot->ZcLine.ZcStartFrames[Slot->SlotIndex] = ~0ULL;
    Slot->InUse                                = 0U;
    if (eng->ActiveOutCount > 0U) {
        eng->ActiveOutCount--;
    }
}

/* Single .text instance publishing live ActiveTuning fields to mapped ASIO SHM Consumer header */
_IRQL_requires_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcPublishTuningToShmExLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN IncludeAsioCpu,
    _In_ LONG ActiveOwner,
    _In_ uint32_t AsioUrbOverride,
    _In_ uint32_t AsioQueueOverride
)
{
    NUDDC_SHM_HEADER* hdr = (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa;

    DevCtx->Hot->Engine.ShmUrbMetaDirty = 1U;

    if (hdr != NULL) {
        const NUDDC_TUNING_PARAMS* t        = &DevCtx->Hot->Engine.ActiveTuning;
        uint32_t                   pubUrbMs = 0U;
        uint32_t                   pubQueue = 0U;

        /*
         * Propagate live TargetAsioCpuIndex updates (including NUDDC_CPU_UNCHANGED
         * to return to automatic OS scheduling) whenever IncludeAsioCpu is set.
         */
        if (IncludeAsioCpu) {
            WriteRelease((volatile LONG*)&hdr->Consumer.RequestedAsioCpu,
                (LONG)t->TargetAsioCpuIndex);
        }
        {
            uint32_t batchCode = NUDDC_EXT_GET_BATCH_CODE(t->ExtFlags);
            uint32_t packed    = NUDDC_SHM_PACK_ASIO_MODE(t->AsioSimdMode, batchCode);
            WriteRelease((volatile LONG*)&hdr->Consumer.RequestedSimdMode,
                (LONG)packed);
        }
        if (NuddcResolveShmTuningPublishValues(
                (int)ActiveOwner,
                t->EffectiveUrbMs,
                t->EffectiveQueueCount,
                AsioUrbOverride,
                AsioQueueOverride,
                &pubUrbMs,
                &pubQueue) != 0) {
            WriteNoFence((volatile LONG*)&hdr->Consumer.ActiveUrbMs, (LONG)pubUrbMs);
            WriteNoFence((volatile LONG*)&hdr->Consumer.ActiveQueueCount, (LONG)pubQueue);
        }
        WriteRelease((volatile LONG*)&hdr->Consumer.ActiveTuningGen,
            (LONG)t->TuningGeneration);
    }
}

_Use_decl_annotations_
__declspec(noinline) void
NuddcPublishTuningToShmLocked(
    PNUDDC_DEVICE_CONTEXT DevCtx,
    BOOLEAN IncludeAsioCpu
)
{
    NuddcPublishTuningToShmExLocked(
        DevCtx,
        IncludeAsioCpu,
        ReadAcquire(&DevCtx->ActiveStreamOwner),
        0U,
        0U
    );
}

/* Pure-GPR WDF_REQUEST_REUSE_PARAMS initializer (prevents MSVC xorps/movups in hot DPC) */
static __forceinline void
NuddcInitRequestReuseParamsNoXmm(
    _Out_ PWDF_REQUEST_REUSE_PARAMS Params
)
{
    volatile uint64_t* p64 = (volatile uint64_t*)Params;

    C_ASSERT(sizeof(WDF_REQUEST_REUSE_PARAMS) == 24U);
    C_ASSERT(WDF_STRUCTURE_SIZE(WDF_REQUEST_REUSE_PARAMS) == 24U);
    C_ASSERT(FIELD_OFFSET(WDF_REQUEST_REUSE_PARAMS, Size) == 0U);
    C_ASSERT(FIELD_OFFSET(WDF_REQUEST_REUSE_PARAMS, Flags) == 4U);
    C_ASSERT(FIELD_OFFSET(WDF_REQUEST_REUSE_PARAMS, Status) == 8U);
    C_ASSERT(FIELD_OFFSET(WDF_REQUEST_REUSE_PARAMS, NewIrp) == 16U);
    C_ASSERT(WDF_REQUEST_REUSE_NO_FLAGS == 0U);
    C_ASSERT(STATUS_SUCCESS == 0L);

    p64[0] = (uint64_t)WDF_STRUCTURE_SIZE(WDF_REQUEST_REUSE_PARAMS);
    p64[1] = 0ULL;
    p64[2] = 0ULL;
}

/* Shared cold helper: latch off Sparse 1-pkt FB IN cleanly on error/miss */
static __declspec(noinline) void
NuddcLatchOffSparseFbLocked(
    _In_ PNUDDC_STREAM_ENGINE Eng,
    _In_ BOOLEAN ResetFbSeed
)
{
    Eng->FbSparseFallbackLatched = 1U;
    Eng->FbSparseActive          = 0U;
    if (ResetFbSeed) {
        Eng->FbFrameSeeded       = 0U;
    }
    Eng->FbWindowMsAccum         = 0U;
    Eng->FbWindowHasValid        = 0U;
    Eng->FbContigConsecEmptyWin  = 0U;
    NuddcPacingClearCrystalLock(&Eng->Pacing);
}

/* Shared 0-DIV WASAPI completion cursor & packet counter advance under SpinLock (.text$04wasapi1) */
#pragma code_seg(".text$04wasapi1")
static __declspec(noinline) BOOLEAN
NuddcAdvanceWasapiCompletedLocked(
    _In_ PNUDDC_KS_STATE Ks,
    _In_ uint32_t DoneFrames,
    _In_ uint64_t QpcTicks
)
{
    BOOLEAN packetsAdvanced = FALSE;

    Ks->CompletedFrames      += (uint64_t)DoneFrames;
    Ks->LastCompletedQpcTicks = QpcTicks;

    if (Ks->BufferFrames > 0U) {
        uint32_t playCur = Ks->PlayRingCursorFrames + DoneFrames;
        while (playCur >= Ks->BufferFrames) {
            playCur -= Ks->BufferFrames;
        }
        Ks->PlayRingCursorFrames = playCur;
        NT_ASSERT(Ks->PlayRingCursorFrames == (uint32_t)(Ks->CompletedFrames % (uint64_t)Ks->BufferFrames));
    }

    if (Ks->NotificationCount > 0U && Ks->PacketFrames > 0U) {
        uint32_t pktAcc  = Ks->PacketFrameAccum + DoneFrames;
        uint32_t pktsAdv = 0U;
        while (pktAcc >= Ks->PacketFrames) {
            pktAcc -= Ks->PacketFrames;
            pktsAdv++;
        }
        Ks->PacketFrameAccum = pktAcc;
        if (pktsAdv > 0U) {
            Ks->CompletedPackets += (uint64_t)pktsAdv;
            packetsAdvanced       = TRUE;
        }
        NT_ASSERT(Ks->CompletedPackets == (Ks->CompletedFrames / (uint64_t)Ks->PacketFrames));
    }

    return packetsAdvanced;
}
#pragma code_seg()

/* Unified locked store/clear for per-rate and isolated 44.1x/48x family PPM cache slots (cold 1 Hz path) */
#pragma optimize("s", on)
static __declspec(noinline) void
NuddcStorePpmCacheLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ int8_t RateSlot,
    _In_ int64_t Rate16_48,
    _In_ BOOLEAN ClearOnly
)
{
    uint32_t slot;
    uint32_t family;
    uint32_t s;

    if (RateSlot < 0 ||
        (uint32_t)RateSlot >= NUDDC_PACING_RATE_CACHE_SLOTS ||
        (ClearOnly == FALSE && Rate16_48 <= 0LL)) {
        return;
    }
    slot   = (uint32_t)RateSlot;
    family = ((slot & 1U) != 0U) ? 1U : 0U;
    /* Invalidate all sibling slots in this crystal family so revisits always use fresh clock */
    for (s = family; s < NUDDC_PACING_RATE_CACHE_SLOTS; s += 2U) {
        DevCtx->CachedRateValid[s] = 0U;
    }
    DevCtx->CachedFamilyValid[family] = 0U;
    if (ClearOnly == FALSE) {
        DevCtx->CachedRate16_48[slot]         = Rate16_48;
        DevCtx->CachedRateValid[slot]         = 1U;
        DevCtx->CachedFamilyBase16_48[family] = NuddcRoundShift64(Rate16_48, slot >> 1);
        DevCtx->CachedFamilyValid[family]     = 1U;
    }
}
#pragma optimize("", on)

/* Feed one deduplicated 62.5 Hz feedback sample, handle seed reject & PPM cache flush (3 reg args) */
#pragma code_seg(".text$03hot")
static __declspec(noinline) void
NuddcCommitFeedbackSampleLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_ uint32_t Fb16_16
)
{
    PNUDDC_STREAM_ENGINE eng        = &DevCtx->Hot->Engine;
    uint32_t             effK       = eng->ActiveTuning.EffectiveIirShiftK;
    uint32_t             filterMode = eng->ActiveTuning.FeedbackFilterMode;

    if (NuddcPacingUpdateFeedbackEx(&eng->Pacing, Fb16_16, effK, filterMode) != 0) {
        int8_t rateSlot = eng->ActiveRateSlot;

        /* Clear stale cross-mode FB degradation counters once a valid in-band sample commits */
        NuddcOnValidFeedbackCommitted(
            &eng->FbContigConsecEmptyWin,
            &eng->FbSparseConsecZeroLen
        );

        /* Invalidate all stale sibling slots & family base immediately when 2-sample verify fails */
        if (eng->Pacing.SeedRejected != 0U) {
            eng->Pacing.SeedRejected = 0U;
            eng->PpmCacheHit         = 0U;
            NuddcStorePpmCacheLocked(DevCtx, rateSlot, 0LL, TRUE);
        }

        if (eng->EffectiveTelemFull != 0U && Hdr != NULL) {
            WriteNoFence((volatile LONG*)&Hdr->LiveTelem.FbLast16_16,
                (LONG)eng->Pacing.FbLast16_16);
            WriteNoFence((volatile LONG*)&Hdr->LiveTelem.FbInCapture,
                (eng->Pacing.CaptureRemaining > 0U) ? 1L : 0L);
            WriteNoFence64((volatile LONG64*)&Hdr->LiveTelem.FbSmoothed32_32,
                (LONG64)eng->Pacing.Rate32_32);
        }

        /*
         * Flush converged crystal ppm (exact slot + isolated 44.1x/48x family)
         * into cold DevCtx tail once every 64 valid FB ticks (~1.024 s) and once on clean stop.
         */
        if (eng->Pacing.CaptureRemaining == 0U &&
            eng->Pacing.SeedVerifyPending == 0U &&
            (eng->Pacing.FeedbackValidCount & 63ULL) == 0ULL) {
            NuddcStorePpmCacheLocked(DevCtx, rateSlot, eng->Pacing.Rate16_48, FALSE);
        }
    }
}
#pragma code_seg()

/* Compact pool metadata transfer block between PAGE alloc/free and non-paged SpinLock helper */
typedef struct _NUDDC_POOL_META {
    uint32_t OutBufBytes;
    uint32_t FbBufBytes;
    uint32_t FbPktStride;
    uint8_t  AllOutContig;
    uint8_t  AllOutBelow4GB;
    uint8_t  FbContig;
    uint8_t  FbBelow4GB;
    uint8_t  OutSlots;
    uint8_t  OutVariants;
    uint8_t  FbVariants;
    uint8_t  OutMaxUrbMs;
    uint8_t  FbMaxUrbMs;
    uint8_t  PoolAllocated;
    CCHAR    OutStackSize;
    CCHAR    FbStackSize;
} NUDDC_POOL_META;

/*
 * Single non-paged SpinLock helper for PAGE-resident pool publish & clear.
 * Keeps every KeAcquireSpinLock strictly in .text (never inside PAGE code).
 */
_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcStreamSetPoolMetaLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ const NUDDC_POOL_META* Meta,
    _Out_opt_ uint8_t* OutPrevFbContig
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (OutPrevFbContig != NULL) {
        *OutPrevFbContig = eng->FbDmaPageIsContiguous;
    }
    eng->AllOutDmaContiguous   = Meta->AllOutContig;
    eng->AllOutDmaBelow4GB     = Meta->AllOutBelow4GB;
    eng->FbDmaPageIsContiguous = Meta->FbContig;
    eng->FbDmaBelow4GB         = Meta->FbBelow4GB;
    eng->PoolOutSlots          = Meta->OutSlots;
    eng->PoolOutVariants       = Meta->OutVariants;
    eng->PoolFbVariants        = Meta->FbVariants;
    eng->PoolMaxUrbMs          = Meta->OutMaxUrbMs;
    eng->PoolMaxFbUrbMs        = Meta->FbMaxUrbMs;
    eng->PoolOutBufBytes       = Meta->OutBufBytes;
    eng->PoolFbBufBytes        = Meta->FbBufBytes;
    eng->PoolFbPktStride       = Meta->FbPktStride;
    eng->PoolOutStackSize      = Meta->OutStackSize;
    eng->PoolFbStackSize       = Meta->FbStackSize;
    eng->PoolAllocated         = Meta->PoolAllocated;
    eng->ShmUrbMetaDirty       = 1U;
    NuddcRefreshEngineDerivedFlagsLocked(eng);
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

/* =========================================================================
 * Pre-allocated Isoch OUT & Feedback IN URB Pools (PASSIVE_LEVEL only)
 * ========================================================================= */

_IRQL_requires_(PASSIVE_LEVEL)
static PVOID
NuddcAllocContigPreferredBuf(
    _In_  SIZE_T Bytes,
    _In_  LONGLONG BoundaryBytes,
    _Out_ uint8_t* OutIsContig,
    _Out_ uint8_t* OutIsBelow4GB
)
{
    PHYSICAL_ADDRESS lowAddr;
    PHYSICAL_ADDRESS highAddr;
    PHYSICAL_ADDRESS boundary;
    PVOID            buf;

    PAGED_CODE();

    lowAddr.QuadPart  = 0LL;
    boundary.QuadPart = BoundaryBytes;

    highAddr.QuadPart = 0xFFFFFFFFLL; /* 32-bit xHCI < 4 GB physical preference */
    buf = MmAllocateContiguousNodeMemory(Bytes, lowAddr, highAddr, boundary, PAGE_READWRITE, MM_ANY_NODE_OK);
    if (buf != NULL) {
        *OutIsContig   = 1U;
        *OutIsBelow4GB = 1U;
        NuddcZeroMemScalar(buf, Bytes);
        return buf;
    }

    highAddr.QuadPart = -1LL;
    buf = MmAllocateContiguousNodeMemory(Bytes, lowAddr, highAddr, boundary, PAGE_READWRITE, MM_ANY_NODE_OK);
    if (buf != NULL) {
        *OutIsContig   = 1U;
        *OutIsBelow4GB = 0U;
        NuddcZeroMemScalar(buf, Bytes);
        return buf;
    }

    *OutIsContig   = 0U;
    *OutIsBelow4GB = 0U;
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, Bytes, NUDDC_POOL_TAG_DMA);
}

_IRQL_requires_(PASSIVE_LEVEL)
_Success_(return >= 0)
static NTSTATUS
NuddcCreateIsochUrb(
    _In_                          PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_                          ULONG NumPackets,
    _Outptr_result_nullonfailure_ WDFMEMORY* OutMem,
    _Outptr_result_nullonfailure_ PURB* OutUrb
)
{
    WDF_OBJECT_ATTRIBUTES attrs;
    WDFMEMORY             mem = NULL;
    PURB                  urb = NULL;
    NTSTATUS              status;

    PAGED_CODE();

    *OutMem = NULL;
    *OutUrb = NULL;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = DevCtx->Device;
    status = WdfUsbTargetDeviceCreateIsochUrb(
        DevCtx->UsbDevice,
        &attrs,
        NumPackets,
        &mem,
        &urb
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (urb == NULL) {
        if (mem != NULL) {
            WdfObjectDelete(mem);
        }
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    *OutMem = mem;
    *OutUrb = urb;
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcInitOutSlotUrbs(
    _Inout_ PNUDDC_OUT_URB_SLOT Slot,
    _In_    uint32_t OutVarCount,
    _In_    USBD_PIPE_HANDLE OutPipeHandle,
    _In_    BOOLEAN InitStaticFields
)
{
    uint32_t v;

    PAGED_CODE();

    Slot->ActiveUrbMem    = NULL;
    Slot->ActiveUrbPtr    = NULL;
    Slot->ActiveUrbValid  = 0U;
    Slot->PoolIdxInFlight = 0U;

    if (OutVarCount > NUDDC_URB_SIZE_VARIANTS) {
        OutVarCount = NUDDC_URB_SIZE_VARIANTS;
    }

    for (v = 0U; v < OutVarCount; ++v) {
        PURB  u     = Slot->Urb[v].Ptr;
        ULONG nPkts = kOutPacketsPerVariant[v];

        if (u == NULL) {
            continue;
        }
        if (InitStaticFields) {
            u->UrbHeader.Length                       = (USHORT)GET_ISO_URB_SIZE(nPkts);
            u->UrbIsochronousTransfer.NumberOfPackets = nPkts;
        }
        u->UrbHeader.Function                    = URB_FUNCTION_ISOCH_TRANSFER;
        u->UrbHeader.Status                      = 0;
        u->UrbIsochronousTransfer.PipeHandle     = OutPipeHandle;
        u->UrbIsochronousTransfer.TransferBuffer = NULL;
        u->UrbIsochronousTransfer.UrbLink        = NULL;
        u->UrbIsochronousTransfer.ErrorCount     = 0;
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcInitFbSlotUrbs(
    _Inout_ PNUDDC_FB_URB_SLOT Slot,
    _In_    uint32_t FbVarCount,
    _In_    USBD_PIPE_HANDLE FbPipeHandle,
    _In_    uint32_t FbPktStride,
    _In_    BOOLEAN InitStaticFields
)
{
    uint32_t v;
    PURB     u;

    PAGED_CODE();

    if (FbVarCount > NUDDC_FB_SIZE_VARIANTS) {
        FbVarCount = NUDDC_FB_SIZE_VARIANTS;
    }

    for (v = 0U; v < FbVarCount; ++v) {
        ULONG nPkts = kFbPacketsPerVariant[v];
        ULONG pIdx;

        u = Slot->UrbPtr[v];
        if (u == NULL) {
            continue;
        }
        if (InitStaticFields) {
            u->UrbHeader.Length                       = (USHORT)GET_ISO_URB_SIZE(nPkts);
            u->UrbIsochronousTransfer.NumberOfPackets = nPkts;
        }
        u->UrbHeader.Function                          = URB_FUNCTION_ISOCH_TRANSFER;
        u->UrbHeader.Status                            = 0;
        u->UrbIsochronousTransfer.PipeHandle           = FbPipeHandle;
        u->UrbIsochronousTransfer.TransferBufferLength = nPkts * FbPktStride;
        u->UrbIsochronousTransfer.TransferBuffer       = NULL;
        u->UrbIsochronousTransfer.TransferBufferMDL    = Slot->DmaMdl;
        u->UrbIsochronousTransfer.UrbLink              = NULL;
        u->UrbIsochronousTransfer.ErrorCount           = 0;
        for (pIdx = 0UL; pIdx < nPkts; ++pIdx) {
            u->UrbIsochronousTransfer.IsoPacket[pIdx].Offset = pIdx * FbPktStride;
            u->UrbIsochronousTransfer.IsoPacket[pIdx].Length = 0;
            u->UrbIsochronousTransfer.IsoPacket[pIdx].Status = 0;
        }
    }

    u = Slot->SparseUrbPtr;
    if (u != NULL) {
        if (InitStaticFields) {
            u->UrbHeader.Length                       = (USHORT)GET_ISO_URB_SIZE(1UL);
            u->UrbIsochronousTransfer.NumberOfPackets = 1UL;
        }
        u->UrbHeader.Function                          = URB_FUNCTION_ISOCH_TRANSFER;
        u->UrbHeader.Status                            = 0;
        u->UrbIsochronousTransfer.PipeHandle           = FbPipeHandle;
        u->UrbIsochronousTransfer.TransferBufferLength = FbPktStride;
        u->UrbIsochronousTransfer.TransferBuffer       = NULL;
        u->UrbIsochronousTransfer.TransferBufferMDL    = Slot->DmaMdl;
        u->UrbIsochronousTransfer.UrbLink              = NULL;
        u->UrbIsochronousTransfer.ErrorCount           = 0;
        u->UrbIsochronousTransfer.IsoPacket[0].Offset  = 0UL;
        u->UrbIsochronousTransfer.IsoPacket[0].Length  = 0UL;
        u->UrbIsochronousTransfer.IsoPacket[0].Status  = 0;
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
_Success_(return >= 0)
static NTSTATUS
NuddcAllocMdlAndBuild(
    _In_  PVOID Buf,
    _In_  ULONG Bytes,
    _Outptr_result_nullonfailure_ PMDL* OutMdl
)
{
    PMDL mdl;

    PAGED_CODE();

    mdl = IoAllocateMdl(Buf, Bytes, FALSE, FALSE, NULL);
    if (mdl == NULL) {
        *OutMdl = NULL;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    MmBuildMdlForNonPagedPool(mdl);
    *OutMdl = mdl;
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcResetOutSlotState(
    _In_ PNUDDC_HOT_RUNTIME Hot,
    _In_ uint32_t SlotIdx
)
{
    PNUDDC_OUT_URB_SLOT slot = &Hot->OutSlots[SlotIdx];

    PAGED_CODE();

    Hot->ZcLine.ZcStartFrames[SlotIdx] = ~0ULL;
    slot->ActiveUrbMem                 = NULL;
    slot->ActiveUrbPtr                 = NULL;
    slot->ActiveUrbValid               = 0U;
    slot->SubmittedFrames              = 0U;
    slot->SubmittedPackets             = 0U;
    slot->UrbMsInFlight                = 0U;
    slot->InUse                        = 0U;
    slot->UsedZeroCopy                 = 0U;
    slot->UsedChainedMdl               = 0U;
    slot->UsedPreroll                  = 0U;
    slot->UsedPostroll                 = 0U;
    slot->PoolIdxInFlight              = 0U;
    slot->UsedExplicitFrame            = 0U;
}

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcResetFbSlotState(
    _Inout_ PNUDDC_FB_URB_SLOT Slot
)
{
    PAGED_CODE();

    Slot->FbMsInFlight       = 0U;
    Slot->SubmittedPackets   = 0U;
    Slot->StartFrameInFlight = 0U;
    Slot->InUse              = 0U;
    Slot->UsedExplicitFrame  = 0U;
    Slot->UsedSparse1Pkt     = 0U;
    Slot->PoolIdxInFlight    = 0U;
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamFreePools(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    uint8_t              fbContig = 0U;
    uint32_t             s;
    uint32_t             v;

    PAGED_CODE();

    /* Atomically clear PoolAllocated & Pool* metadata under SpinLock BEFORE freeing */
    {
        NUDDC_POOL_META zeroMeta;
        NuddcZeroMemScalar(&zeroMeta, sizeof(zeroMeta));
        NuddcStreamSetPoolMetaLocked(DevCtx, &zeroMeta, &fbContig);
    }

    for (s = 0U; s < NUDDC_OUT_URB_SLOTS; ++s) {
        PNUDDC_OUT_URB_SLOT slot = &hot->OutSlots[s];

        for (v = 0U; v < NUDDC_URB_SIZE_VARIANTS; ++v) {
            if (slot->Urb[v].Mem != NULL) {
                WdfObjectDelete(slot->Urb[v].Mem);
                slot->Urb[v].Mem = NULL;
            }
            slot->Urb[v].Ptr = NULL;
        }
        if (slot->Request != NULL) {
            WdfObjectDelete(slot->Request);
            slot->Request = NULL;
        }
        NuddcCleanupPartialMdls(slot, TRUE);
        if (slot->PartialMdl != NULL) {
            IoFreeMdl(slot->PartialMdl);
            slot->PartialMdl = NULL;
        }
        if (slot->PartialMdl2 != NULL) {
            IoFreeMdl(slot->PartialMdl2);
            slot->PartialMdl2 = NULL;
        }
        if (slot->DmaMdl != NULL) {
            IoFreeMdl(slot->DmaMdl);
            slot->DmaMdl = NULL;
        }
        if (slot->DmaBuf != NULL) {
            if (slot->DmaBufIsContiguous != 0U) {
                MmFreeContiguousMemory(slot->DmaBuf);
            } else {
                ExFreePoolWithTag(slot->DmaBuf, NUDDC_POOL_TAG_DMA);
            }
            slot->DmaBuf = NULL;
        }
        slot->DmaBufIsContiguous = 0U;
        slot->DmaBufPages        = 0U;
        NuddcResetOutSlotState(hot, s);
    }

    for (s = 0U; s < NUDDC_FB_URB_SLOTS; ++s) {
        PNUDDC_FB_URB_SLOT slot = &hot->FbSlots[s];

        for (v = 0U; v < NUDDC_FB_SIZE_VARIANTS; ++v) {
            if (slot->UrbMem[v] != NULL) {
                WdfObjectDelete(slot->UrbMem[v]);
                slot->UrbMem[v] = NULL;
            }
            slot->UrbPtr[v] = NULL;
        }
        if (slot->SparseUrbMem != NULL) {
            WdfObjectDelete(slot->SparseUrbMem);
            slot->SparseUrbMem = NULL;
        }
        slot->SparseUrbPtr = NULL;

        if (slot->Request != NULL) {
            WdfObjectDelete(slot->Request);
            slot->Request = NULL;
        }
        if (slot->DmaMdl != NULL) {
            IoFreeMdl(slot->DmaMdl);
            slot->DmaMdl = NULL;
        }
        /* DmaBuf points into shared FbDmaPage freed below */
        slot->DmaBuf      = NULL;
        slot->DmaBufBytes = 0U;
        NuddcResetFbSlotState(slot);
    }

    if (eng->FbDmaPage != NULL) {
        if (fbContig != 0U) {
            MmFreeContiguousMemory(eng->FbDmaPage);
        } else {
            ExFreePoolWithTag(eng->FbDmaPage, NUDDC_POOL_TAG_DMA);
        }
        eng->FbDmaPage = NULL;
    }
}

/*
 * Prepare retained <4 GB DMA / MDL / Isoch URB pools for idle reuse across clean
 * STOP -> START / PAUSE -> RUN transitions. MUST be called with 0 active URBs BEFORE
 * returning IF 1 to Zero-Bandwidth Alt 0 so WdfRequestReuse immediately drops all KMDF
 * format-context references to the outgoing WDFUSBPIPE objects.
 */
_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcStreamResetPoolsForIdleReuse(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PNUDDC_HOT_RUNTIME       hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE     eng = &hot->Engine;
    WDF_REQUEST_REUSE_PARAMS reuseParams;
    uint32_t                 s;

    PAGED_CODE();

    if (eng->PoolAllocated == 0U) {
        return;
    }

    WDF_REQUEST_REUSE_PARAMS_INIT(&reuseParams, WDF_REQUEST_REUSE_NO_FLAGS, STATUS_SUCCESS);

    for (s = 0U; s < (uint32_t)eng->PoolOutSlots && s < NUDDC_OUT_URB_SLOTS; ++s) {
        PNUDDC_OUT_URB_SLOT slot = &hot->OutSlots[s];

        NuddcCleanupPartialMdls(slot, TRUE);
        if (slot->Request == NULL || !NT_SUCCESS(WdfRequestReuse(slot->Request, &reuseParams))) {
            NuddcStreamFreePools(DevCtx);
            return;
        }
        NuddcResetOutSlotState(hot, s);
    }

    for (s = 0U; s < NUDDC_FB_URB_SLOTS; ++s) {
        PNUDDC_FB_URB_SLOT slot = &hot->FbSlots[s];

        if (slot->Request == NULL || !NT_SUCCESS(WdfRequestReuse(slot->Request, &reuseParams))) {
            NuddcStreamFreePools(DevCtx);
            return;
        }
        NuddcResetFbSlotState(slot);
    }
}

/*
 * Compute rate-adaptive and WaveRT-session-adaptive DMA pool geometry:
 *   - <= 192 kHz ASIO:    allows up to 16 ms (128-pkt) OUT URBs; outBufBytes <= 28 KB (<= 64 KB boundary)
 *   - 352.8 / 384 kHz:    <= 8 ms OUT (64-pkt, 24/28 KB <= 64 KB), <= 4 slots (live 8msxQ3 <-> 4msxQ4), <= 16 ms FB
 *   - >= 705.6 kHz:       <= 1 ms OUT (8-pkt),  <= 4 slots, <= 4 ms FB
 *   - WASAPI:             clamped cleanly per WaveRT periodMs
 */
_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcCalcPoolGeometry(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _Out_ uint8_t*  OutSlots,
    _Out_ uint8_t*  OutVariants,
    _Out_ uint8_t*  OutMaxUrbMs,
    _Out_ uint32_t* OutBufBytes,
    _Out_ uint8_t*  FbVariants,
    _Out_ uint8_t*  FbMaxUrbMs,
    _Out_ uint32_t* FbBufBytes,
    _Out_ uint32_t* FbPktStride
)
{
    PNUDDC_STREAM_ENGINE eng          = &DevCtx->Hot->Engine;
    uint32_t             sampleRateHz = eng->SampleRateHz;
    uint32_t             outMaxPkt    = eng->ActiveAltCap.OutMaxPacketSize;
    uint32_t             maxUrbMs     = NUDDC_MAX_URB_MS;
    uint32_t             maxSlots     = NUDDC_OUT_URB_SLOTS;
    uint32_t             maxFbMs      = 16U;
    uint32_t             fbStride     = eng->ActiveAltCap.FbMaxPacketSize;
    uint32_t             fbBytes;
    uint32_t             outBytes;

    PAGED_CODE();

    if (sampleRateHz == 0U) {
        sampleRateHz = 192000U; /* Conservative fallback */
    }
    if (outMaxPkt < NUDDC_FRAME_STRIDE_BYTES || outMaxPkt > 1024U) {
        outMaxPkt = 776U; /* Real HW default */
    }

    /* Rate-based hard ceilings matching NuddcTuningApplyClamp */
    NuddcCalcRatePoolLimits(sampleRateHz, &maxUrbMs, &maxSlots, &maxFbMs);

    /* WaveRT session ceilings unified via NuddcCalcWasapiSafeUrbQueue (dual query) */
    if (ReadAcquire(&DevCtx->ActiveStreamOwner) == NUDDC_OWNER_WASAPI &&
        DevCtx->Ks.BufferFrames > 0U) {
        uint32_t notifCount    = DevCtx->Ks.NotificationCount;
        uint32_t periodFrames  = (notifCount >= 2U)
                               ? (DevCtx->Ks.BufferFrames / notifCount)
                               : (DevCtx->Ks.BufferFrames / 2U);
        uint32_t effPacketMode = NuddcKernelResolveWasapiEffPacketMode(
            sampleRateHz,
            DevCtx->Ks.BufferFrames,
            notifCount,
            (uint32_t)NuddcKsIsPacketModeLocked(DevCtx)
        );
        uint32_t safeMaxUrbMs  = maxUrbMs;
        uint32_t safeMaxSlots  = maxSlots;
        uint32_t unusedQ       = 0U;
        uint32_t unusedU       = 0U;

        /* Dual query: (maxUrbMs, Q2) for OutMaxUrbMs and (1 ms, maxSlots) for OutSlots cap */
        NuddcCalcWasapiSafeUrbQueue(
            sampleRateHz,
            periodFrames,
            notifCount,
            effPacketMode,
            maxUrbMs,
            NUDDC_MIN_QUEUE_COUNT,
            &safeMaxUrbMs,
            &unusedQ
        );
        NuddcCalcWasapiSafeUrbQueue(
            sampleRateHz,
            periodFrames,
            notifCount,
            effPacketMode,
            NUDDC_MIN_URB_MS,
            maxSlots,
            &unusedU,
            &safeMaxSlots
        );
        maxUrbMs = safeMaxUrbMs;
        maxSlots = safeMaxSlots;
    }

    if (maxSlots < NUDDC_MIN_QUEUE_COUNT) {
        maxSlots = NUDDC_MIN_QUEUE_COUNT;
    } else if (maxSlots > NUDDC_OUT_URB_SLOTS) {
        maxSlots = NUDDC_OUT_URB_SLOTS;
    }

    /* +2% (+20,000 ppm, 4x the +/-0.5% FB sanity gate) + 16 frames headroom, rounded to PAGE_SIZE */
    outBytes = NuddcCalcOutPoolBytes(sampleRateHz, maxUrbMs, outMaxPkt);

    if (fbStride < 4U || fbStride > 16U) {
        fbStride = 4U;
    }
    fbBytes = maxFbMs * fbStride;
    if (fbBytes < NUDDC_FB_DMA_BUF_BYTES) {
        fbBytes = NUDDC_FB_DMA_BUF_BYTES;
    }

    *OutSlots    = (uint8_t)maxSlots;
    *OutVariants = (uint8_t)(NuddcUrbMsToPoolIndex(maxUrbMs) + 1U);
    *OutMaxUrbMs = (uint8_t)maxUrbMs;
    *OutBufBytes = outBytes;
    *FbVariants  = (uint8_t)(NuddcFbUrbMsToPoolIndex(maxFbMs) + 1U);
    *FbMaxUrbMs  = (uint8_t)maxFbMs;
    *FbBufBytes  = fbBytes;
    *FbPktStride = fbStride;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcStreamAllocPools(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PNUDDC_HOT_RUNTIME    hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE  eng = &hot->Engine;
    uint8_t               outSlotCount;
    uint8_t               outVarCount;
    uint8_t               outMaxUrbMs;
    uint32_t              outBufBytes;
    uint8_t               fbVarCount;
    uint8_t               fbMaxUrbMs;
    uint32_t              fbBufBytes;
    uint32_t              fbPktStride;
    uint32_t              fbSlotStride;
    USBD_PIPE_HANDLE      outPipeHandle;
    WDFIOTARGET           outIoTarget;
    USBD_PIPE_HANDLE      fbPipeHandle;
    WDFIOTARGET           fbIoTarget;
    uint32_t              s;
    uint32_t              v;
    uint8_t               allOutContig   = 1U;
    uint8_t               allOutBelow4GB = 1U;
    uint8_t               fbContig       = 0U;
    uint8_t               fbBelow4GB     = 0U;
    NTSTATUS              status;
    WDF_OBJECT_ATTRIBUTES attrs;
    LONGLONG              outBoundary;
    PDEVICE_OBJECT        outTargetDev;
    PDEVICE_OBJECT        fbTargetDev;
    CCHAR                 outStackSize;
    CCHAR                 fbStackSize;

    PAGED_CODE();

    NuddcCalcPoolGeometry(
        DevCtx,
        &outSlotCount,
        &outVarCount,
        &outMaxUrbMs,
        &outBufBytes,
        &fbVarCount,
        &fbMaxUrbMs,
        &fbBufBytes,
        &fbPktStride
    );

    outPipeHandle = DevCtx->OutPipeHandle;
    outIoTarget   = DevCtx->OutIoTarget;
    fbPipeHandle  = DevCtx->FbPipeHandle;
    fbIoTarget    = DevCtx->FbIoTarget;
    if (outPipeHandle == NULL || outIoTarget == NULL || fbPipeHandle == NULL || fbIoTarget == NULL) {
        if (eng->PoolAllocated != 0U) {
            NuddcStreamFreePools(DevCtx);
        }
        return STATUS_INVALID_DEVICE_STATE;
    }

    outTargetDev = WdfIoTargetWdmGetTargetDeviceObject(outIoTarget);
    fbTargetDev  = WdfIoTargetWdmGetTargetDeviceObject(fbIoTarget);
    outStackSize = (outTargetDev != NULL) ? outTargetDev->StackSize : 0;
    fbStackSize  = (fbTargetDev  != NULL) ? fbTargetDev->StackSize  : 0;

    /*
     * Fast path: reuse pre-allocated <4 GB contiguous DMA buffers, MDLs, WDFREQUESTs,
     * and USBD Isoch URBs when geometry and IRP stack size match identically.
     * Refreshes PipeHandle / Status / ErrorCount / FB TransferBufferLength for new Alt 1 pipes.
     */
    if (eng->PoolAllocated != 0U) {
        BOOLEAN canReuse = (
            eng->PoolOutSlots    == outSlotCount &&
            eng->PoolOutVariants == outVarCount &&
            eng->PoolMaxUrbMs    == outMaxUrbMs &&
            eng->PoolOutBufBytes == outBufBytes &&
            eng->PoolFbVariants  == fbVarCount &&
            eng->PoolMaxFbUrbMs  == fbMaxUrbMs &&
            eng->PoolFbBufBytes  == fbBufBytes &&
            eng->PoolFbPktStride == fbPktStride &&
            outStackSize > 0 &&
            fbStackSize  > 0 &&
            outStackSize <= eng->PoolOutStackSize &&
            fbStackSize  <= eng->PoolFbStackSize &&
            eng->FbDmaPage != NULL
        ) ? TRUE : FALSE;

        if (canReuse) {
            for (s = 0U; s < NUDDC_OUT_URB_SLOTS; ++s) {
                hot->ZcLine.ZcStartFrames[s] = ~0ULL;
            }
            for (s = 0U; s < (uint32_t)outSlotCount && s < NUDDC_OUT_URB_SLOTS; ++s) {
                PNUDDC_OUT_URB_SLOT slot = &hot->OutSlots[s];
                NuddcCleanupPartialMdls(slot, TRUE);
                if (slot->DmaBuf != NULL) {
                    NuddcZeroMemScalar(slot->DmaBuf, outBufBytes);
                }
                NT_ASSERT((outBufBytes & 511U) == 0U && (outBufBytes >> 9) <= 255U);
                slot->DmaBufPages = ((outBufBytes >> 9) <= 255U) ? (uint8_t)(outBufBytes >> 9) : 255U;
                NuddcResetOutSlotState(hot, s);
                NuddcInitOutSlotUrbs(slot, outVarCount, outPipeHandle, FALSE);
            }

            NuddcZeroMemScalar(eng->FbDmaPage, PAGE_SIZE);
            for (s = 0U; s < NUDDC_FB_URB_SLOTS; ++s) {
                PNUDDC_FB_URB_SLOT slot = &hot->FbSlots[s];
                NuddcResetFbSlotState(slot);
                NuddcInitFbSlotUrbs(slot, fbVarCount, fbPipeHandle, fbPktStride, FALSE);
            }

            NUDDC_LOG_INFO("Pools REUSED: rate=%u Hz, OutSlots=%u x %uB (%u vars, max=%ums), FbVars=%u, OutContig=%u(<4G=%u), Fb<4G=%u",
                eng->SampleRateHz,
                (unsigned)outSlotCount,
                outBufBytes,
                (unsigned)outVarCount,
                (unsigned)outMaxUrbMs,
                (unsigned)fbVarCount,
                (unsigned)eng->AllOutDmaContiguous,
                (unsigned)eng->AllOutDmaBelow4GB,
                (unsigned)eng->FbDmaBelow4GB);
            return STATUS_SUCCESS;
        }

        /* Geometry or IRP stack size changed: free old pool before allocating new one */
        NuddcStreamFreePools(DevCtx);
    }

    /* Keep <=64KB fallback DMA buffers strictly inside a single 64KB xHCI TRB boundary (0% splits) */
    outBoundary = (outBufBytes <= 0x10000U) ? 0x10000LL : 0LL;

    /* Clear all OUT slots and ZcStartFrames so unallocated upper slots remain clean */
    NuddcZeroMemScalar(hot->OutSlots, sizeof(hot->OutSlots));
    for (s = 0U; s < NUDDC_OUT_URB_SLOTS; ++s) {
        hot->ZcLine.ZcStartFrames[s] = ~0ULL;
    }

    /* Allocate rate/session-adaptive OUT slots: <4GB contiguous DmaBuf + PartialMdl/2 + URBs */
    for (s = 0U; s < (uint32_t)outSlotCount && s < NUDDC_OUT_URB_SLOTS; ++s) {
        PNUDDC_OUT_URB_SLOT slot = &hot->OutSlots[s];
        uint8_t             slotBelow4GB = 0U;

        slot->DevCtx    = DevCtx;
        slot->SlotIndex = (uint8_t)s;

        slot->DmaBuf = NuddcAllocContigPreferredBuf(
            outBufBytes,
            outBoundary,
            &slot->DmaBufIsContiguous,
            &slotBelow4GB
        );
        if (slot->DmaBuf == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto Fail;
        }
        NT_ASSERT((outBufBytes & 511U) == 0U && (outBufBytes >> 9) <= 255U);
        slot->DmaBufPages = ((outBufBytes >> 9) <= 255U) ? (uint8_t)(outBufBytes >> 9) : 255U;
        if (slot->DmaBufIsContiguous == 0U) {
            allOutContig = 0U;
        }
        if (slotBelow4GB == 0U) {
            allOutBelow4GB = 0U;
        }

        status = NuddcAllocMdlAndBuild(slot->DmaBuf, outBufBytes, &slot->DmaMdl);
        if (!NT_SUCCESS(status)) {
            goto Fail;
        }

        /*
         * Pre-allocate both PartialMdl and PartialMdl2 sized for worst-case sub-page
         * alignment (PAGE_SIZE - 1) covering outBufBytes so IoBuildPartialMdl can NEVER
         * trigger Bug Check 0x40 (TARGET_MDL_TOO_SMALL) on direct or chained-MDL wraps.
         */
        {
            PMDL* pmdls[2] = { &slot->PartialMdl, &slot->PartialMdl2 };
            uint32_t m;
            for (m = 0U; m < 2U; ++m) {
                *pmdls[m] = IoAllocateMdl(
                    (PVOID)(ULONG_PTR)(PAGE_SIZE - 1),
                    outBufBytes,
                    FALSE,
                    FALSE,
                    NULL
                );
                if (*pmdls[m] == NULL) {
                    status = STATUS_INSUFFICIENT_RESOURCES;
                    goto Fail;
                }
            }
        }

        WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
        attrs.ParentObject = DevCtx->Device;
        status = WdfRequestCreate(
            &attrs,
            outIoTarget,
            &slot->Request
        );
        if (!NT_SUCCESS(status)) {
            goto Fail;
        }

        for (v = 0U; v < (uint32_t)outVarCount && v < NUDDC_URB_SIZE_VARIANTS; ++v) {
            status = NuddcCreateIsochUrb(
                DevCtx,
                kOutPacketsPerVariant[v],
                &slot->Urb[v].Mem,
                &slot->Urb[v].Ptr
            );
            if (!NT_SUCCESS(status)) {
                goto Fail;
            }
        }
        NuddcInitOutSlotUrbs(slot, outVarCount, outPipeHandle, TRUE);
    }

    /*
     * Allocate a single <4 GB-preferred 4 KB page shared by FbSlots[0..1].DmaBuf
     * (+0x00 and +0x40 on 4B stride; 64B-aligned, 0 page straddles, 0 false sharing).
     */
    eng->FbDmaPage = NuddcAllocContigPreferredBuf(PAGE_SIZE, 0x10000LL, &fbContig, &fbBelow4GB);
    if (eng->FbDmaPage == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Fail;
    }
    /* Record FbDmaPageIsContiguous while PoolAllocated == 0 so Fail: cleanup frees symmetrically */
    eng->FbDmaPageIsContiguous = fbContig;

    fbSlotStride = (fbBufBytes <= 64U) ? 64U : ((fbBufBytes + 63U) & ~63U);

    /* Allocate 2 rotating Feedback IN slots: contiguous variants + 1-packet Sparse URB */
    for (s = 0U; s < NUDDC_FB_URB_SLOTS; ++s) {
        PNUDDC_FB_URB_SLOT slot = &hot->FbSlots[s];

        NuddcZeroMemScalar(slot, sizeof(*slot));
        slot->DevCtx            = DevCtx;
        slot->SlotIndex         = (uint8_t)s;
        slot->PacketStrideBytes = (uint16_t)fbPktStride;
        slot->DmaBufBytes       = (uint16_t)fbBufBytes;
        slot->DmaBuf            = ((uint8_t*)eng->FbDmaPage) + ((SIZE_T)s * fbSlotStride);

        status = NuddcAllocMdlAndBuild(slot->DmaBuf, fbBufBytes, &slot->DmaMdl);
        if (!NT_SUCCESS(status)) {
            goto Fail;
        }

        WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
        attrs.ParentObject = DevCtx->Device;
        status = WdfRequestCreate(
            &attrs,
            fbIoTarget,
            &slot->Request
        );
        if (!NT_SUCCESS(status)) {
            goto Fail;
        }

        for (v = 0U; v < (uint32_t)fbVarCount && v < NUDDC_FB_SIZE_VARIANTS; ++v) {
            status = NuddcCreateIsochUrb(
                DevCtx,
                kFbPacketsPerVariant[v],
                &slot->UrbMem[v],
                &slot->UrbPtr[v]
            );
            if (!NT_SUCCESS(status)) {
                goto Fail;
            }
        }

        /* 1-packet Isoch URB for Sparse 16 ms Explicit-StartFrame FB IN */
        status = NuddcCreateIsochUrb(DevCtx, 1UL, &slot->SparseUrbMem, &slot->SparseUrbPtr);
        if (!NT_SUCCESS(status)) {
            goto Fail;
        }
        NuddcInitFbSlotUrbs(slot, fbVarCount, fbPipeHandle, fbPktStride, TRUE);
    }

    /* Publish Pool* & PoolAllocated atomically under SpinLock (non-paged helper) */
    {
        NUDDC_POOL_META meta;
        meta.OutBufBytes    = outBufBytes;
        meta.FbBufBytes     = fbBufBytes;
        meta.FbPktStride    = fbPktStride;
        meta.AllOutContig   = allOutContig;
        meta.AllOutBelow4GB = allOutBelow4GB;
        meta.FbContig       = fbContig;
        meta.FbBelow4GB     = fbBelow4GB;
        meta.OutSlots       = outSlotCount;
        meta.OutVariants    = outVarCount;
        meta.FbVariants     = fbVarCount;
        meta.OutMaxUrbMs    = outMaxUrbMs;
        meta.FbMaxUrbMs     = fbMaxUrbMs;
        meta.PoolAllocated  = 1U;
        meta.OutStackSize   = outStackSize;
        meta.FbStackSize    = fbStackSize;
        NuddcStreamSetPoolMetaLocked(DevCtx, &meta, NULL);
    }

    NUDDC_LOG_INFO("Pools allocated: rate=%u Hz, OutSlots=%u x %uB (%u vars, max=%ums), FbVars=%u, OutContig=%u(<4G=%u), Fb<4G=%u",
        eng->SampleRateHz,
        (unsigned)outSlotCount,
        outBufBytes,
        (unsigned)outVarCount,
        (unsigned)outMaxUrbMs,
        (unsigned)fbVarCount,
        (unsigned)allOutContig,
        (unsigned)allOutBelow4GB,
        (unsigned)fbBelow4GB);
    return STATUS_SUCCESS;

Fail:
    NuddcStreamFreePools(DevCtx);
    return status;
}

/* =========================================================================
 * Non-Paged Cold DPC Helpers (__declspec(noinline))
 * Outlined outside the hot /Ot region so steady-state DPC .text stays tiny
 * and Sparse 1-pkt FB avoids multi-packet loop Spectre lfence stalls.
 * ========================================================================= */

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) BOOLEAN
NuddcRetryChainedOutFallback(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _Inout_ NUDDC_OUT_SUBMIT_PLAN* Plan
);

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) uint32_t
NuddcRecoverOutDispatchFailCold(
    _In_    PNUDDC_DEVICE_CONTEXT DevCtx,
    _Inout_ NUDDC_OUT_SUBMIT_PLAN* Plan,
    _In_    BOOLEAN ChainedInvalid,
    _In_    LARGE_INTEGER QpcStart,
    _Inout_ PKEVENT* InOutAsioNotifyEvent
);

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcRecordOutTelemFullCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ LARGE_INTEGER QpcStart
);

/* Shared cold helper: check whether ASIO ring holds >= 2x UrbMs of unsubmitted audio frames */
static __declspec(noinline) BOOLEAN
NuddcHasAsioRingHeadroomLockedCold(
    _In_ const NUDDC_STREAM_ENGINE* Eng,
    _In_ const NUDDC_SHM_HEADER* Hdr,
    _In_ uint32_t UrbMs
)
{
    uint64_t rSub       = Eng->SubmittedFrameIndex;
    uint64_t rWr        = (uint64_t)ReadAcquire64((volatile LONG64*)&Hdr->Producer.WriteFrameIndex);
    uint64_t rFill      = (rWr >= rSub && (rWr - rSub) <= (uint64_t)Eng->ActiveRingCapFrames)
                        ? (rWr - rSub)
                        : 0ULL;
    uint32_t needFrames = (uint32_t)((Eng->Pacing.Rate32_32 * (uint64_t)(UrbMs * 8U)) >> 32) + 8U;

    return (rFill >= (uint64_t)needFrames * 2ULL) ? TRUE : FALSE;
}

static __declspec(noinline) void
NuddcApplyAsioUrbRampLockedCold(
    _Inout_ PNUDDC_STREAM_ENGINE Eng,
    _In_ const NUDDC_SHM_HEADER* Hdr,
    _In_ uint32_t TargetUrbMs,
    _Inout_ uint32_t* InOutUrbMs,
    _Inout_ uint32_t* InOutPoolIdx
)
{
    uint32_t urbMs = *InOutUrbMs;

    while (urbMs > 1U && !NuddcHasAsioRingHeadroomLockedCold(Eng, Hdr, urbMs)) {
        urbMs >>= 1;
    }

    if (urbMs >= TargetUrbMs) {
        Eng->AsioUrbRampHoldCount = 0U;
        Eng->FbFrameSeeded        = 0U; /* Re-align Sparse FB once final TargetUrbMs is reached */
        Eng->ShmUrbMetaDirty      = 1U;
    } else {
        Eng->AsioUrbRampHoldCount--;
        *InOutUrbMs               = urbMs;
        *InOutPoolIdx             = NuddcUrbMsToPoolIndex(urbMs);
    }
}

/* Outlined cold helper: resolve target URB variant, ASIO growth ramp, and CL0 cache fill (3 reg args) */
static __declspec(noinline) PURB
NuddcLoadSlotUrbCacheLockedCold(
    _In_     LONG Owner,
    _In_opt_ const NUDDC_SHM_HEADER* Hdr,
    _Inout_  PNUDDC_OUT_URB_SLOT Slot
)
{
    PNUDDC_STREAM_ENGINE eng = &Slot->DevCtx->Hot->Engine;
    uint32_t             targetUrbMs;
    uint32_t             urbMs;
    uint32_t             poolIdx;

    if (eng->PoolOutVariants == 0U) {
        return NULL;
    }

    poolIdx     = (uint32_t)eng->EffectiveOutPoolIdx;
    NT_ASSERT(poolIdx < (uint32_t)eng->PoolOutVariants && poolIdx < NUDDC_URB_SIZE_VARIANTS);
    if (poolIdx >= (uint32_t)eng->PoolOutVariants) {
        poolIdx = (uint32_t)eng->PoolOutVariants - 1U;
    }
    if (poolIdx >= NUDDC_URB_SIZE_VARIANTS) {
        poolIdx = NUDDC_URB_SIZE_VARIANTS - 1U;
    }
    targetUrbMs = 1U << poolIdx;
    urbMs       = targetUrbMs;

    if (Owner == NUDDC_OWNER_ASIO &&
        Hdr != NULL &&
        eng->PrerollFramesRemaining == 0U &&
        eng->AsioUrbRampHoldCount > 0U) {
        NuddcApplyAsioUrbRampLockedCold(eng, Hdr, targetUrbMs, &urbMs, &poolIdx);
    }

    if (Slot->ActiveUrbValid != 0U && (uint32_t)Slot->PoolIdxInFlight == poolIdx) {
        return Slot->ActiveUrbPtr;
    }
    return NuddcOutSlotRefreshActiveUrbCold(Slot, poolIdx);
}

static __declspec(noinline) void
NuddcSyncAsioShmUrbMetaLockedCold(
    _Inout_ PNUDDC_STREAM_ENGINE Eng,
    _In_    NUDDC_SHM_HEADER* Hdr
)
{
    uint32_t targetUrbMs = Eng->ActiveTuning.EffectiveUrbMs;

    if (Eng->PoolMaxUrbMs > 0U && targetUrbMs > (uint32_t)Eng->PoolMaxUrbMs) {
        targetUrbMs = (uint32_t)Eng->PoolMaxUrbMs;
    }
    NuddcSyncShmUrbMetaAndClearDirty(
        Hdr,
        targetUrbMs,
        Eng->ActiveTuning.EffectiveQueueCount,
        Eng->ActiveTuning.TuningGeneration,
        &Eng->ShmUrbMetaDirty
    );
}

#define NUDDC_PUB_FLAG_SAFE_READ   0x80000000U
#define NUDDC_PUB_FRAMES_MASK      0x0000FFFFU

static __declspec(noinline) void
NuddcPublishAsioSafeReadAndTimingSeqLockedCold(
    _In_     PNUDDC_HOT_RUNTIME Hot,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_     uint32_t PublishFlags,
    _In_     uint64_t QpcTicks
)
{
    PNUDDC_STREAM_ENGINE eng            = &Hot->Engine;
    BOOLEAN              updateSafeRead = ((PublishFlags & NUDDC_PUB_FLAG_SAFE_READ) != 0U) ? TRUE : FALSE;
    uint32_t             completed      = PublishFlags & NUDDC_PUB_FRAMES_MASK;
    uint64_t             safeReadNow    = 0ULL;
    BOOLEAN              writeSafe      = FALSE;
    uint32_t             xrunNow;
    uint64_t             newPresented   = 0ULL;
    uint32_t             prevSeq;
    uint32_t             evenSeq;

    if (Hdr == NULL || (!updateSafeRead && completed == 0U)) {
        return;
    }

    if (updateSafeRead) {
        writeSafe = NuddcAdvanceSafeReadLocked(Hot, &safeReadNow);
    }
    xrunNow = eng->RingUnderrunCount;
    if (completed != 0U) {
        newPresented         = eng->PresentedFrames + (uint64_t)completed;
        eng->PresentedFrames = newPresented;
    }
    prevSeq        = eng->TimingSeq;
    prevSeq       += (prevSeq & 1U);
    evenSeq        = NuddcPublishAsio5TupleTimingSeq(
        Hdr,
        prevSeq,
        0,
        0ULL,
        xrunNow,
        writeSafe ? 1 : 0,
        safeReadNow,
        (completed != 0U) ? 1 : 0,
        newPresented,
        QpcTicks
    );
    eng->TimingSeq = evenSeq;
}

static __declspec(noinline) uint32_t
NuddcCountDroppedIsoPacketsCold(
    _In_ const URB* Urb,
    _In_ uint32_t SubmittedPackets,
    _In_ NTSTATUS IoStatus
)
{
    uint32_t dropped = 0U;
    uint32_t i;

    for (i = 0U; i < SubmittedPackets; ++i) {
        if (!USBD_SUCCESS(Urb->UrbIsochronousTransfer.IsoPacket[i].Status)) {
            dropped++;
        }
    }
    if (!NT_SUCCESS(IoStatus) && dropped == 0U) {
        dropped = SubmittedPackets;
    }
    return dropped;
}

static __declspec(noinline) void
NuddcPrepareOutPrerollLockedCold(
    _In_ LONG Owner,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_ PNUDDC_OUT_URB_SLOT Slot,
    _In_ uint32_t TotalFrames,
    _In_ uint32_t CompletedPresentedFrames,
    _In_ int64_t CompletedQpcTicks,
    _Inout_ NUDDC_OUT_SUBMIT_PLAN* Plan
)
{
    PNUDDC_HOT_RUNTIME   hot = Slot->DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;

    eng->PrerollFramesRemaining = (eng->PrerollFramesRemaining > TotalFrames)
                                ? (eng->PrerollFramesRemaining - TotalFrames)
                                : 0U;

    NuddcFillSilenceFrames(Slot->DmaBuf, TotalFrames, eng->SilenceWord);

    Slot->UsedZeroCopy   = 0U;
    Slot->UsedChainedMdl = 0U;
    Slot->UsedPreroll    = 1U;
    Slot->UsedPostroll   = 0U;
    if (Owner == NUDDC_OWNER_ASIO) {
        hot->ZcLine.ZcStartFrames[Slot->SlotIndex] = ~0ULL;
    }
    eng->LastOutEndedWithSilence = 1U;

    Plan->IsPreroll = 1U;

    if (Owner == NUDDC_OWNER_ASIO && Hdr != NULL) {
        if (CompletedPresentedFrames != 0U) {
            NuddcPublishAsioSafeReadAndTimingSeqLockedCold(
                hot,
                Hdr,
                CompletedPresentedFrames & NUDDC_PUB_FRAMES_MASK,
                (uint64_t)CompletedQpcTicks
            );
        }
        if (eng->ShmUrbMetaDirty != 0U) {
            NuddcSyncAsioShmUrbMetaLockedCold(eng, Hdr);
        }
    }
}

static __declspec(noinline) void
NuddcCopyRingFramesToDmaCold(
    _Out_writes_bytes_(CopyFrames * NUDDC_FRAME_STRIDE_BYTES) void* DstBuf,
    _In_ const uint8_t* RingBase,
    _In_ uint32_t RingCapFrames,
    _In_ uint32_t StartPos,
    _In_ uint32_t CopyFrames,
    _In_ uint8_t SrcStrideBytes
)
{
    uint32_t rem    = CopyFrames;
    uint32_t dstOff = 0U;
    uint32_t pos    = StartPos;

    while (rem > 0U) {
        uint32_t       chunk  = RingCapFrames - pos;
        uint8_t*       dstPtr = ((uint8_t*)DstBuf) + ((SIZE_T)dstOff * NUDDC_FRAME_STRIDE_BYTES);
        const uint8_t* srcPtr = RingBase + ((SIZE_T)pos * (SIZE_T)SrcStrideBytes);

        if (chunk > rem) {
            chunk = rem;
        }
        if (SrcStrideBytes == NUDDC_FRAME_STRIDE_BYTES) {
            NuddcCopyMemScalar(dstPtr, srcPtr, (SIZE_T)chunk * NUDDC_FRAME_STRIDE_BYTES);
        } else {
            NuddcExpandPcmFramesToS32((int32_t*)dstPtr, srcPtr, chunk, SrcStrideBytes);
        }
        dstOff += chunk;
        rem    -= chunk;
        pos     = 0U;
    }
}

/* Unified ASIO/WASAPI copy-fallback & underrun-silence filler under SpinLock (7 args) */
static __declspec(noinline) void
NuddcPrepareCopyFallbackLockedCold(
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_     PNUDDC_OUT_URB_SLOT Slot,
    _In_     uint64_t SubIdx,
    _In_     uint32_t StartPos,
    _In_     uint32_t CopyFrames,
    _In_     uint32_t TotalFrames,
    _In_     uint32_t CopyFlags
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = Slot->DevCtx;
    PNUDDC_HOT_RUNTIME    hot    = devCtx->Hot;
    PNUDDC_STREAM_ENGINE  eng    = &hot->Engine;
    const uint8_t*        ringBase;
    uint32_t              ringCapFrames;
    uint8_t               frameStrideBytes;
    BOOLEAN               muteAll          = ((CopyFlags & NUDDC_COPY_FLAG_MUTE_ALL) != 0U) ? TRUE : FALSE;
    BOOLEAN               suppressUnderrun = ((CopyFlags & NUDDC_COPY_FLAG_SUPPRESS_XRUN) != 0U) ? TRUE : FALSE;
    uint32_t              readFrames       = muteAll ? 0U : CopyFrames;

    if (Hdr != NULL) {
        ringBase         = NUDDC_SHM_RING_BYTES(Hdr);
        ringCapFrames    = eng->ActiveRingCapFrames;
        frameStrideBytes = NUDDC_FRAME_STRIDE_BYTES;
    } else {
        ringBase         = (const uint8_t*)devCtx->Ks.WaveRtKernelVa;
        ringCapFrames    = devCtx->Ks.BufferFrames;
        frameStrideBytes = devCtx->Ks.FrameStrideBytes;
    }

    Slot->UsedZeroCopy   = 0U;
    Slot->UsedChainedMdl = 0U;
    Slot->UsedPostroll   = 0U;
    if (Hdr != NULL) {
        hot->ZcLine.ZcStartFrames[Slot->SlotIndex] = ~0ULL;
    }

    if (readFrames > 0U) {
        NuddcCopyRingFramesToDmaCold(
            Slot->DmaBuf,
            ringBase,
            ringCapFrames,
            StartPos,
            readFrames,
            frameStrideBytes
        );
    }

    if (readFrames < TotalFrames) {
        NuddcFillSilenceFrames(
            ((uint8_t*)Slot->DmaBuf) + ((SIZE_T)readFrames * NUDDC_FRAME_STRIDE_BYTES),
            TotalFrames - readFrames,
            eng->SilenceWord
        );
        if (!muteAll && !suppressUnderrun) {
            eng->RingUnderrunCount++;
        }
        eng->LastOutEndedWithSilence = 1U;
    } else {
        eng->LastOutEndedWithSilence = (!muteAll && TotalFrames > 0U) ? 0U : 1U;
    }

    if (Hdr != NULL) {
        eng->SubmittedFrameIndex = SubIdx + (uint64_t)CopyFrames;
    }
    eng->CopyFallbackUrbCount++;
}

/*
 * Graceful click-free stop post-roll step or post-roll retire under SpinLock (3 reg args).
 * Returns NUDDC_POSTROLL_SUBMIT when Plan0 is armed, NUDDC_POSTROLL_ABORTED if an active
 * post-roll aborted cleanly, or 0U on normal post-roll retirement.
 */
_Success_(return != 0U)
static __declspec(noinline) uint32_t
NuddcStepOutPostrollLockedCold(
    _In_  PNUDDC_OUT_URB_SLOT Slot,
    _In_  BOOLEAN AbortPostroll,
    _Out_ NUDDC_OUT_SUBMIT_PLAN* Plan0
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = Slot->DevCtx;
    PNUDDC_HOT_RUNTIME    hot    = devCtx->Hot;
    PNUDDC_STREAM_ENGINE  eng    = &hot->Engine;

    if (!AbortPostroll &&
        eng->PostrollUrbsRemaining > 0U &&
        ReadAcquire(&devCtx->HardwarePresent) != 0 &&
        ReadAcquire(&devCtx->DeviceInD0) != 0) {
        uint32_t urbMs;
        uint32_t poolIdx;
        uint32_t numPackets;
        uint32_t totalFrames;
        uint32_t totalBytes;
        uint32_t startFrame = 0U;
        ULONG    transferFlags;
        uint32_t fadeRem;
        uint32_t fadeStep;
        uint32_t rampCount  = 0U;
        PURB     urb;

        NuddcZeroMemScalar(Plan0, sizeof(*Plan0));
        Plan0->Slot = Slot;

        if (devCtx->OutIsochPipe == NULL || eng->PoolOutVariants == 0U || Slot->DmaBuf == NULL) {
            goto Abort;
        }

        urbMs   = NuddcResolvePostrollUrbMs(eng->PostrollUrbMs, eng->ActiveTuning.EffectiveUrbMs);
        poolIdx = NuddcUrbMsToPoolIndex(urbMs);
        if (poolIdx >= (uint32_t)eng->PoolOutVariants) {
            poolIdx = (uint32_t)eng->PoolOutVariants - 1U;
            urbMs   = 1U << poolIdx;
        }
        urb = NuddcOutSlotRefreshActiveUrbCold(Slot, poolIdx);
        if (urb == NULL) {
            goto Abort;
        }

        numPackets  = 8U << poolIdx;
        totalFrames = NuddcPacingFillIsochUrbPackets(
            &eng->Pacing,
            eng->ActiveTuning.PacingMode,
            numPackets,
            urb->UrbIsochronousTransfer.IsoPacket
        );
        totalBytes = totalFrames * NUDDC_FRAME_STRIDE_BYTES;
        if (totalFrames == 0U || totalBytes > (((uint32_t)Slot->DmaBufPages) << 9)) {
            goto Abort;
        }

        if (eng->ActiveTuning.StartMode == NUDDC_START_EXPLICIT_FRAME &&
            eng->ExplicitFrameSeeded != 0U) {
            transferFlags           = USBD_TRANSFER_DIRECTION_OUT;
            startFrame              = eng->NextOutStartFrame;
            eng->NextOutStartFrame += urbMs;
            Slot->UsedExplicitFrame = 1U;
        } else {
            transferFlags           = USBD_TRANSFER_DIRECTION_OUT | USBD_START_ISO_TRANSFER_ASAP;
            Slot->UsedExplicitFrame = 0U;
        }

        fadeRem  = eng->PostrollFadeRemainingFrames;
        fadeStep = eng->PostrollFadeStepQ30;
        if (fadeRem > 0U && fadeStep > 0U) {
            int32_t* dst  = (int32_t*)Slot->DmaBuf;
            int32_t  l0   = eng->PostrollLastL;
            int32_t  r0   = eng->PostrollLastR;
            uint32_t uQ30 = eng->PostrollFadeUQ30;
            uint32_t f;

            rampCount = (fadeRem < totalFrames) ? fadeRem : totalFrames;
            for (f = rampCount; f > 0U; --f) {
                uint32_t gainQ30;
                uQ30   += fadeStep;
                gainQ30 = NuddcSmoothstepFadeDownQ30(uQ30);
                dst[0]  = NuddcScaleS32ByQ30(l0, gainQ30);
                dst[1]  = NuddcScaleS32ByQ30(r0, gainQ30);
                dst    += 2;
            }
            eng->PostrollFadeUQ30            = uQ30;
            eng->PostrollFadeRemainingFrames = fadeRem - rampCount;
        }
        NuddcFillSilenceFrames(
            ((uint8_t*)Slot->DmaBuf) + ((SIZE_T)rampCount * NUDDC_FRAME_STRIDE_BYTES),
            totalFrames - rampCount,
            eng->SilenceWord
        );

        NT_ASSERT(Slot->UsedZeroCopy == 0U && Slot->UsedChainedMdl == 0U && Slot->UsedPreroll == 0U);
        Slot->UsedPostroll  = 1U;
        Slot->UrbMsInFlight = (uint8_t)urbMs;
        if (ReadAcquire(&devCtx->ActiveStreamOwner) == NUDDC_OWNER_ASIO) {
            hot->ZcLine.ZcStartFrames[Slot->SlotIndex] = ~0ULL;
        }

        Plan0->UrbMs         = urbMs;
        Plan0->NumPackets    = numPackets;
        Plan0->PoolIdx       = poolIdx;
        Plan0->TotalFrames   = totalFrames;
        Plan0->TotalBytes    = totalBytes;
        Plan0->StartFrame    = startFrame;
        Plan0->TransferFlags = transferFlags;
        Plan0->IsPostroll    = 1U;
        Plan0->Valid         = 1U;

        eng->PostrollUrbsRemaining--;
        return NUDDC_POSTROLL_SUBMIT;

    Abort:
        eng->PostrollUrbsRemaining = 0U;
        eng->PostrollUrbMs         = 0U;
        eng->DrainingPostroll      = 0U;
        NuddcResetOutSlotLocked(hot, Slot);
        return NUDDC_POSTROLL_ABORTED;
    }

    NuddcResetOutSlotLocked(hot, Slot);
    return 0U;
}

/*
 * Outlined contiguous multi-packet FB deduplication loop (3 reg args; keeps Sparse 1-pkt
 * hot completion free of loop bounds Spectre lfence barriers).
 */
static __declspec(noinline) void
NuddcProcessContiguousFbLockedCold(
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_     PNUDDC_FB_URB_SLOT Slot,
    _In_     PURB Urb
)
{
    PNUDDC_DEVICE_CONTEXT devCtx     = Slot->DevCtx;
    PNUDDC_STREAM_ENGINE  eng        = &devCtx->Hot->Engine;
    uint32_t              numPackets = Slot->SubmittedPackets;
    uint32_t              i;

    for (i = 0U; i < numPackets; ++i) {
        USBD_STATUS pktStatus = Urb->UrbIsochronousTransfer.IsoPacket[i].Status;
        ULONG       pktLen    = Urb->UrbIsochronousTransfer.IsoPacket[i].Length;
        ULONG       pktOff    = Urb->UrbIsochronousTransfer.IsoPacket[i].Offset;

        if (USBD_SUCCESS(pktStatus)) {
            if (pktLen == 4UL &&
                pktOff <= Slot->DmaBufBytes &&
                (Slot->DmaBufBytes - pktOff) >= 4UL) {
                uint32_t rawFb;
                RtlCopyMemory(&rawFb, ((const uint8_t*)Slot->DmaBuf) + pktOff, sizeof(rawFb));
                eng->FbWindowLastValid16_16 = rawFb;
                eng->FbWindowHasValid       = 1U;
            } else if (pktLen != 0UL) {
                eng->Pacing.FeedbackInvalidCount++;
            }
        } else {
            eng->Pacing.FeedbackInvalidCount++;
        }

        eng->FbWindowMsAccum++;
        if (eng->FbWindowMsAccum >= NUDDC_FB_WINDOW_DEDUP_MS) {
            eng->FbWindowMsAccum = 0U;
            if (eng->FbWindowHasValid != 0U) {
                uint32_t fb16_16 = eng->FbWindowLastValid16_16;
                eng->FbWindowHasValid       = 0U;
                eng->FbContigConsecEmptyWin = 0U;
                NuddcCommitFeedbackSampleLocked(devCtx, Hdr, fb16_16);
            } else {
                NuddcPacingOnContiguousEmptyWindow(&eng->Pacing, &eng->FbContigConsecEmptyWin);
            }
        }
    }
}

/*
 * Outlined cold fallback for non-zero Sparse 1-pkt IsoPacket[0].Offset (3 reg args),
 * keeping hot NuddcFbUrbCompletion free of Spectre lfence.
 */
static __declspec(noinline) void
NuddcHandleSparseFbOffsetCold(
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_     PNUDDC_FB_URB_SLOT Slot,
    _In_     ULONG PktOff
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = Slot->DevCtx;
    PNUDDC_STREAM_ENGINE  eng    = &devCtx->Hot->Engine;

    if (PktOff <= Slot->DmaBufBytes &&
        (Slot->DmaBufBytes - PktOff) >= 4UL) {
        uint32_t rawFb;
        RtlCopyMemory(&rawFb, ((const uint8_t*)Slot->DmaBuf) + PktOff, sizeof(rawFb));
        eng->FbSparseConsecZeroLen = 0U;
        NuddcCommitFeedbackSampleLocked(devCtx, Hdr, rawFb);
    } else {
        eng->Pacing.FeedbackInvalidCount++;
    }
}

/*
 * Outlined cold handler for Sparse 1-pkt FB pktLen==0 phase hop & 4-miss auto-fallback (2 reg args).
 * Hop +stepMs if EffectiveUrbMs <= 8 (preserving OUT_end+1 alignment), else +1 (at 16 ms URB,
 * +1 avoids splitting 62.5 Hz OUT+FB into permanent 125 Hz wakes).
 */
static __declspec(noinline) void
NuddcHandleSparseFbZeroLenLockedCold(
    _Inout_ PNUDDC_STREAM_ENGINE Eng,
    _In_    uint32_t SlotStartFrame
)
{
    Eng->FbSparseConsecZeroLen++;
    if (Eng->FbSparseConsecZeroLen >= NUDDC_FB_SPARSE_MAX_ZERO_LEN) {
        NuddcLatchOffSparseFbLocked(Eng, TRUE);
    } else if (Eng->FbFrameSeeded != 0U &&
               ((Eng->NextFbStartFrame - SlotStartFrame) & 15U) == 0U) {
        uint32_t stepMs = Eng->ActiveTuning.EffectiveUrbMs;
        uint32_t hopMs  = (stepMs > 0U && stepMs <= 8U) ? stepMs : 1U;
        Eng->NextFbStartFrame += hopMs;
    }
}

/* =========================================================================
 * Isoch OUT URB Preparation (Inside SpinLock) & Dispatch (Outside SpinLock)
 * Compact /O1 I-cache packing for branch-heavy DPC glue (inner 128-pkt Delta-Sigma
 * loop in NuddcPacingFillIsochUrbPackets remains strictly /Ot MaxSpeed).
 * ========================================================================= */

/* Outlined cold helper: non-steady OUT StartFrame resolution (ASAP or Explicit re-seed; 4 reg args) */
static __declspec(noinline) void
NuddcResolveOutFrameLockedCold(
    _In_    PNUDDC_OUT_URB_SLOT Slot,
    _In_    uint32_t PrepFlags,
    _In_    ULONG CurBusFrame,
    _Inout_ NUDDC_OUT_SUBMIT_PLAN* Plan
)
{
    PNUDDC_HOT_RUNTIME   hot   = Slot->DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng   = &hot->Engine;
    uint32_t             urbMs = 1U << (Slot->PoolIdxInFlight & 7U);

    if (eng->ActiveTuning.StartMode == NUDDC_START_ASAP ||
        (PrepFlags & NUDDC_PREP_FLAG_FORCE_ASAP) != 0U) {
        Plan->TransferFlags      = USBD_TRANSFER_DIRECTION_OUT | USBD_START_ISO_TRANSFER_ASAP;
        Plan->StartFrame         = 0U;
        eng->ExplicitFrameSeeded = 0U;
        Slot->UsedExplicitFrame  = 0U;
        if (eng->ActiveTuning.StartMode == NUDDC_START_ASAP &&
            (PrepFlags & NUDDC_PREP_FLAG_FORCE_ASAP) == 0U) {
            BOOLEAN  hasOtherExplicit = FALSE;
            uint32_t sIdx;
            for (sIdx = 0U; sIdx < NUDDC_OUT_URB_SLOTS; ++sIdx) {
                const NUDDC_OUT_URB_SLOT* other = &hot->OutSlots[sIdx];
                if (other != Slot && other->InUse != 0U && other->UsedExplicitFrame != 0U) {
                    hasOtherExplicit = TRUE;
                    break;
                }
            }
            if (!hasOtherExplicit) {
                eng->OutFrameEverSeeded = 0U;
            }
        }
        return;
    }

    if (eng->ExplicitFrameSeeded == 0U &&
        (PrepFlags & NUDDC_PREP_FLAG_HAS_BUS_FRM) != 0U) {
        uint32_t asapClearance = 0U;
        uint32_t sIdx;

        for (sIdx = 0U; sIdx < NUDDC_OUT_URB_SLOTS; ++sIdx) {
            const NUDDC_OUT_URB_SLOT* other = &hot->OutSlots[sIdx];
            if (other != Slot && other->InUse != 0U && other->UsedExplicitFrame == 0U) {
                asapClearance += other->UrbMsInFlight;
            }
        }
        eng->NextOutStartFrame = NuddcCalcReseedOutStartFrame(
            (uint32_t)CurBusFrame,
            eng->ActiveTuning.StartMarginFrames,
            eng->ConsecutiveBadStartFrames,
            asapClearance,
            eng->OutFrameEverSeeded,
            eng->NextOutStartFrame
        );
        eng->ExplicitFrameSeeded = 1U;
        eng->OutFrameEverSeeded  = 1U;
    }

    if (eng->ExplicitFrameSeeded != 0U) {
        Plan->TransferFlags     = USBD_TRANSFER_DIRECTION_OUT;
        Plan->StartFrame        = eng->NextOutStartFrame;
        eng->NextOutStartFrame += urbMs;
        Slot->UsedExplicitFrame = 1U;
    } else {
        Plan->TransferFlags     = USBD_TRANSFER_DIRECTION_OUT | USBD_START_ISO_TRANSFER_ASAP;
        Plan->StartFrame        = 0U;
        Slot->UsedExplicitFrame = 0U;
    }
}

/* Shared ASIO/WASAPI Direct Zero-Copy + Chained Partial-MDL plan builder under SpinLock (8 args) */
#pragma code_seg(".text$01hot")
static __declspec(noinline) BOOLEAN
NuddcTrySetupZeroCopyOutLocked(
    _In_ LONG Owner,
    _In_ PNUDDC_OUT_URB_SLOT Slot,
    _In_opt_ PMDL SourceDmaMdl,
    _In_ uint64_t SubIdx,
    _In_ uint32_t StartPos,
    _In_ uint32_t RingCap,
    _In_ uint32_t TotalFrames,
    _Inout_ NUDDC_OUT_SUBMIT_PLAN* Plan
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = Slot->DevCtx;
    PNUDDC_HOT_RUNTIME    hot    = devCtx->Hot;
    PNUDDC_STREAM_ENGINE  eng    = &hot->Engine;

    if (eng->ActiveTuning.ZeroCopyMode == 0U ||
        SourceDmaMdl == NULL ||
        Slot->PartialMdl == NULL ||
        TotalFrames == 0U) {
        return FALSE;
    }

    if ((StartPos + TotalFrames) <= RingCap) {
        Slot->UsedChainedMdl = 0U;
        Plan->UseChainedMdl  = 0U;
        goto CommitZc;
    }

    {
        uint32_t firstFrames  = RingCap - StartPos;
        uint32_t secondFrames = (TotalFrames > firstFrames) ? (TotalFrames - firstFrames) : 0U;
        uint32_t firstBytes   = firstFrames  * NUDDC_FRAME_STRIDE_BYTES;
        uint32_t secondBytes  = secondFrames * NUDDC_FRAME_STRIDE_BYTES;

        if (devCtx->ChainedMdlsSupported &&
            ((eng->ActiveTuning.ExtFlags & NUDDC_EXT_REQ_CHAINED_MDL) != 0U) &&
            (eng->ChainedMdlFallbackLatched == 0U) &&
            (Slot->PartialMdl2 != NULL) &&
            (TotalFrames <= RingCap) &&
            (firstBytes > 0U) &&
            (secondBytes > 0U)) {
            Slot->UsedChainedMdl = 1U;
            Plan->UseChainedMdl  = 1U;
            Plan->FirstBytes     = firstBytes;
            Plan->SecondBytes    = secondBytes;
            goto CommitZc;
        }
    }

    return FALSE;

CommitZc:
    Slot->UsedZeroCopy = 1U;
    if (Owner == NUDDC_OWNER_ASIO) {
        hot->ZcLine.ZcStartFrames[Slot->SlotIndex] = SubIdx;
        eng->SubmittedFrameIndex = SubIdx + (uint64_t)TotalFrames;
    }
    Plan->UseZeroCopy        = 1U;
    Plan->ShmDmaMdl          = SourceDmaMdl;
    Plan->ZeroCopyByteOffset = StartPos * NUDDC_FRAME_STRIDE_BYTES;
    eng->LastOutEndedWithSilence = 0U;
    eng->ZeroCopyUrbCount++;
    return TRUE;
}

_Success_(return != FALSE)
static BOOLEAN
NuddcPrepareOutSlotLocked(
    _In_     LONG Owner,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_     PNUDDC_OUT_URB_SLOT Slot,
    _In_     uint32_t PrepFlags,
    _In_     ULONG CurBusFrame,
    _In_     int64_t CompletedQpcTicks,
    _Out_    NUDDC_OUT_SUBMIT_PLAN* Plan,
    _Inout_  PBOOLEAN ShouldSignal
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = Slot->DevCtx;
    PNUDDC_HOT_RUNTIME    hot    = devCtx->Hot;
    PNUDDC_STREAM_ENGINE  eng    = &hot->Engine;
    uint32_t              urbMs;
    uint32_t              numPackets;
    uint32_t              poolIdx;
    uint32_t              totalFrames;
    uint32_t              totalBytes;
    uint32_t              completedFrames = (PrepFlags & NUDDC_PREP_PRESENTED_MASK);
    uint64_t              subIdx;
    uint64_t              writeIdx;
    uint32_t              prodFlags;
    uint64_t              avail;
    uint32_t              copyFrames;
    uint32_t              startPos;
    uint64_t              writeIdxAfter;
    uint32_t              prodFlagsAfter;
    uint32_t              ringFill;
    uint32_t              lowWaterMark;
    PURB                  urb;

    /* Explicit scalar init avoids transitive call memset (XMM0) in Hot-6 DPC */
    Plan->Slot          = Slot;
    Plan->UseZeroCopy   = 0U;
    Plan->UseChainedMdl = 0U;
    Plan->IsPreroll     = 0U;
    Plan->IsPostroll    = 0U;
    Plan->Valid         = 0U;

    if (devCtx->OutIsochPipe == NULL) {
        return FALSE;
    }

    if (Owner == NUDDC_OWNER_ASIO) {
        if (Hdr == NULL) {
            return FALSE;
        }
    } else if (Owner == NUDDC_OWNER_WASAPI) {
        if (devCtx->Ks.BufferAttached == 0U ||
            devCtx->Ks.WaveRtKernelVa == NULL ||
            devCtx->Ks.BufferFrames == 0U) {
            return FALSE;
        }
    } else {
        return FALSE;
    }

    /* TA-T2-3: Cached CL6 EffectiveOutPoolIdx (0 bsr, 0 branch, 0 lfence, 0 .rdata load) */
    poolIdx = (uint32_t)eng->EffectiveOutPoolIdx;
    NT_ASSERT(poolIdx < (uint32_t)eng->PoolOutVariants && poolIdx < NUDDC_URB_SIZE_VARIANTS);
    poolIdx = (poolIdx < NUDDC_URB_SIZE_VARIANTS) ? poolIdx : (NUDDC_URB_SIZE_VARIANTS - 1U);
    if (Slot->ActiveUrbValid != 0U &&
        (uint32_t)Slot->PoolIdxInFlight == poolIdx &&
        (Owner != NUDDC_OWNER_ASIO || eng->AsioUrbRampHoldCount == 0U)) {
        urb = Slot->ActiveUrbPtr;
    } else {
        urb     = NuddcLoadSlotUrbCacheLockedCold(Owner, Hdr, Slot);
        poolIdx = (uint32_t)(Slot->PoolIdxInFlight & 7U);
    }
    if (urb == NULL) {
        return FALSE;
    }
    urbMs      = 1U << poolIdx;
    numPackets = urbMs << 3;

    totalFrames = NuddcPacingFillIsochUrbPackets(
        &eng->Pacing,
        eng->ActiveTuning.PacingMode,
        numPackets,
        urb->UrbIsochronousTransfer.IsoPacket
    );

    {
        uint32_t maxFrames   = (Owner == NUDDC_OWNER_ASIO) ? eng->ActiveRingCapFrames : 0xFFFFFFFFU;
        uint32_t dmaBufBytes = ((uint32_t)Slot->DmaBufPages) << 9;
        uint32_t validMask   = NuddcOutBoundsSpectreMask64(totalFrames, dmaBufBytes, maxFrames);
        totalFrames &= validMask;
        if (validMask == 0U) {
            return FALSE;
        }
        totalBytes = totalFrames * NUDDC_FRAME_STRIDE_BYTES;
    }

    /* Steady-state Explicit StartFrame inline; ASAP / unseeded outlined to cold .text */
    if (eng->ActiveTuning.StartMode == NUDDC_START_EXPLICIT_FRAME &&
        (PrepFlags & NUDDC_PREP_FLAG_FORCE_ASAP) == 0U &&
        eng->ExplicitFrameSeeded != 0U) {
        Plan->TransferFlags     = USBD_TRANSFER_DIRECTION_OUT;
        Plan->StartFrame        = eng->NextOutStartFrame;
        eng->NextOutStartFrame += urbMs; /* StartFrame is in 1 ms frames */
        Slot->UsedExplicitFrame = 1U;
    } else {
        NuddcResolveOutFrameLockedCold(Slot, PrepFlags, CurBusFrame, Plan);
    }

    /* Rate-Change-Only Digital-Zero Pre-Roll (outlined cold helper; 1 check in steady state) */
    if (eng->PrerollFramesRemaining > 0U) {
        /* If a packet-based WaveRT client sends SetWritePacket after KSSTATE_RUN while
         * preroll is still active (strict == 1U; preserve >= 20 ms Exclusive Event 2U),
         * cancel remaining preroll immediately to avoid notification stall. */
        if (Owner == NUDDC_OWNER_WASAPI && NuddcKsIsPacketModeLocked(devCtx) == 1U) {
            eng->PrerollFramesRemaining = 0U;
        } else {
            NuddcPrepareOutPrerollLockedCold(
                Owner,
                Hdr,
                Slot,
                totalFrames,
                completedFrames,
                CompletedQpcTicks,
                Plan
            );
            goto Prepared;
        }
    }

    if (Owner == NUDDC_OWNER_ASIO) {
        /* Consume ASIO SPSC ring slice from SubmittedFrameIndex */
        uint32_t ringCap  = eng->ActiveRingCapFrames;
        uint32_t ringMask = eng->ActiveRingMask;

        Slot->UsedPreroll  = 0U;
        Slot->UsedPostroll = 0U;

        subIdx    = eng->SubmittedFrameIndex;
        writeIdx  = (uint64_t)ReadAcquire64((volatile LONG64*)&Hdr->Producer.WriteFrameIndex);
        prodFlags = (uint32_t)ReadAcquire((volatile LONG*)&Hdr->Producer.ProducerFlags);
        avail     = (writeIdx >= subIdx) ? (writeIdx - subIdx) : 0ULL;

        if (avail > (uint64_t)ringCap) {
            /* Defensive guard against corrupted user-space WriteFrameIndex */
            avail = 0ULL;
        }

        copyFrames = (avail < (uint64_t)totalFrames) ? (uint32_t)avail : totalFrames;
        startPos   = (uint32_t)(subIdx & (uint64_t)ringMask);

        if ((prodFlags & NUDDC_PROD_FLAG_MUTE_REQUEST) != 0U ||
            copyFrames != totalFrames ||
            !NuddcTrySetupZeroCopyOutLocked(
                Owner,
                Slot,
                devCtx->Shm.ShmDmaMdl,
                subIdx,
                startPos,
                ringCap,
                totalFrames,
                Plan)) {
            NuddcPrepareCopyFallbackLockedCold(
                Hdr,
                Slot,
                subIdx,
                startPos,
                copyFrames,
                totalFrames,
                ((prodFlags & NUDDC_PROD_FLAG_MUTE_REQUEST) != 0U) ? NUDDC_COPY_FLAG_MUTE_ALL : 0U
            );
        }

        /*
         * Single SHM->Consumer CL 2 write burst strictly BEFORE KeMemoryBarrier()
         * (S-2 atomic 5-tuple TimingSeq bracket, TA-T2-2):
         * Compute monotonic SafeReadFrameIndex and preload all 5 tuple values strictly
         * BEFORE opening odd TimingSeq so the odd..even window emits ONLY pure
         * register-to-SHM stores (0 calls, 0 Engine/ZcLine loads) while keeping all 5
         * contract fields strictly atomic against lock-free readers.
         */
        {
            uint64_t safeReadNow = 0ULL;
            BOOLEAN  writeSafe   = NuddcAdvanceSafeReadLocked(hot, &safeReadNow);
            uint64_t subNow      = eng->SubmittedFrameIndex;
            uint32_t xrunNow     = eng->RingUnderrunCount;
            uint64_t newPres     = 0ULL;
            uint64_t qpcVal      = 0ULL;
            uint32_t prevSeq     = eng->TimingSeq;

            prevSeq += (prevSeq & 1U);
            if (completedFrames != 0U) {
                /* Hoist volatile stack load cleanly (0 C28112) */
                qpcVal               = (uint64_t)(*(const volatile int64_t*)&CompletedQpcTicks);
                newPres              = eng->PresentedFrames + (uint64_t)completedFrames;
                eng->PresentedFrames = newPres;
            }
            eng->TimingSeq = prevSeq + 2U;

            (void)NuddcPublishAsio5TupleTimingSeq(
                Hdr,
                prevSeq,
                1,
                subNow,
                xrunNow,
                writeSafe ? 1 : 0,
                safeReadNow,
                (completedFrames != 0U) ? 1 : 0,
                newPres,
                qpcVal
            );
        }
        if (eng->ShmUrbMetaDirty != 0U) {
            NuddcSyncAsioShmUrbMetaLockedCold(eng, Hdr);
        }

        /*
         * Dekker wakeup protocol:
         * Full memory barrier ensures Consumer.SubmittedFrameIndex / ReadFrameIndex /
         * TimingSeq stores are globally visible BEFORE inspecting ProducerFlags (WAITING).
         */
        KeMemoryBarrier();

        prodFlagsAfter = (uint32_t)ReadAcquire((volatile LONG*)&Hdr->Producer.ProducerFlags);

        {
            uint8_t telemFull = eng->EffectiveTelemFull;
            if ((prodFlagsAfter & NUDDC_PROD_FLAG_WAITING) != 0U || telemFull != 0U) {
                writeIdxAfter = (uint64_t)ReadAcquire64((volatile LONG64*)&Hdr->Producer.WriteFrameIndex);
                ringFill = (writeIdxAfter >= eng->SubmittedFrameIndex &&
                            (writeIdxAfter - eng->SubmittedFrameIndex) <= (uint64_t)ringCap)
                         ? (uint32_t)(writeIdxAfter - eng->SubmittedFrameIndex)
                         : 0U;
                if (telemFull != 0U) {
                    WriteNoFence((volatile LONG*)&Hdr->LiveTelem.RingFillFrames, (LONG)ringFill);
                }
            } else {
                writeIdxAfter = 0ULL;
                ringFill      = 0U;
            }
        }

        if ((prodFlagsAfter & NUDDC_PROD_FLAG_WAITING) == 0U) {
            eng->LastNotifiedWriteIdx  = ~0ULL;
            eng->LastNotifiedThreshold = 0U;
        } else {
            lowWaterMark = (uint32_t)ReadAcquire((volatile LONG*)&Hdr->Producer.NotifyThreshold);
            if (lowWaterMark == 0U) {
                lowWaterMark = (eng->AsioBufferFrames != 0U) ? eng->AsioBufferFrames : 1024U;
            }
            if (lowWaterMark < NUDDC_ASIO_MIN_BUFFER_FRAMES) {
                lowWaterMark = NUDDC_ASIO_MIN_BUFFER_FRAMES;
            } else if (lowWaterMark > (ringCap / 2U)) {
                lowWaterMark = ringCap / 2U;
            }

            if (ringFill <= lowWaterMark &&
                devCtx->Shm.NotifyEvent != NULL &&
                (writeIdxAfter != eng->LastNotifiedWriteIdx ||
                 lowWaterMark != eng->LastNotifiedThreshold ||
                 ringFill == 0U)) {
                eng->LastNotifiedWriteIdx  = writeIdxAfter;
                eng->LastNotifiedThreshold = lowWaterMark;
                *ShouldSignal              = TRUE;
            }
        }
    } else {
        /*
         * WASAPI WaveRT cyclic buffer path (zero 64-bit DIV/MOD + lock-free ProdLine read):
         *   - Reads 64-bit epoch-tagged ProdLine.WriteStatePacked once via ReadAcquire64
         *   - Shared Direct Partial-MDL + Chained Partial-MDL Zero-Copy setup (0% CopyFallback)
         */
        PNUDDC_KS_STATE ks        = &devCtx->Ks;
        uint32_t        bufFrames = ks->BufferFrames;
        uint64_t        wstate    = (uint64_t)ReadAcquire64(&hot->ProdLine.WriteStatePacked);
        uint16_t        wEpoch    = (uint16_t)(wstate >> NUDDC_KS_WSTATE_EPOCH_SHIFT);
        uint8_t         eosRecvd  = 0U;
        uint32_t        nextCur;

        Slot->UsedPreroll  = 0U;
        Slot->UsedPostroll = 0U;

        subIdx   = eng->SubmittedFrameIndex;
        startPos = ks->SubmitRingCursorFrames;
        NT_ASSERT(startPos == (uint32_t)(subIdx % (uint64_t)bufFrames));

        if (wEpoch == ks->ResetEpoch && (wstate & NUDDC_KS_WSTATE_PKTMODE_BIT) != 0ULL) {
            uint64_t validWrite = wstate & NUDDC_KS_WSTATE_FRAMES_MASK;
            eosRecvd   = ((wstate & NUDDC_KS_WSTATE_EOS_BIT) != 0ULL) ? 1U : 0U;
            avail      = (validWrite > subIdx) ? (validWrite - subIdx) : 0ULL;
            copyFrames = (avail < (uint64_t)totalFrames) ? (uint32_t)avail : totalFrames;
        } else {
            copyFrames = totalFrames;
        }

        if (ks->FrameStrideBytes != NUDDC_FRAME_STRIDE_BYTES ||
            copyFrames != totalFrames ||
            !NuddcTrySetupZeroCopyOutLocked(
                Owner,
                Slot,
                ks->WaveRtDmaMdl,
                subIdx,
                startPos,
                bufFrames,
                totalFrames,
                Plan)) {
            NuddcPrepareCopyFallbackLockedCold(
                NULL,
                Slot,
                subIdx,
                startPos,
                copyFrames,
                totalFrames,
                (eosRecvd != 0U) ? NUDDC_COPY_FLAG_SUPPRESS_XRUN : 0U
            );
        }

        /* WaveRT hardware clock always advances by wire frames sent; update 0-DIV ring cursor */
        eng->SubmittedFrameIndex = subIdx + (uint64_t)totalFrames;
        nextCur = startPos + totalFrames;
        while (nextCur >= bufFrames) {
            nextCur -= bufFrames;
        }
        ks->SubmitRingCursorFrames = nextCur;
        NT_ASSERT(ks->SubmitRingCursorFrames == (uint32_t)(eng->SubmittedFrameIndex % (uint64_t)bufFrames));
    }

Prepared:
    Slot->UrbMsInFlight = (uint8_t)urbMs;
    Plan->UrbMs         = urbMs;
    Plan->NumPackets    = numPackets;
    Plan->PoolIdx       = poolIdx;
    Plan->TotalFrames   = totalFrames;
    Plan->TotalBytes    = totalBytes;
    Plan->Valid         = 1U;
    return TRUE;
}

/*
 * Build PartialMdl (direct or chained), populate URB, reuse/format Request, and send
 * OUTSIDE SpinLock (2 reg args). Returns NUDDC_DISPATCH_SENT on success, or 0 /
 * NUDDC_DISPATCH_CHAINED_INVALID on failure after cleaning up PartialMdls.
 */
static uint32_t
NuddcDispatchPreparedOutSlot(
    _In_ const NUDDC_OUT_SUBMIT_PLAN* Plan,
    _In_ uint8_t ParentSyncDepth
)
{
    PNUDDC_OUT_URB_SLOT      slot         = Plan->Slot;
    PNUDDC_DEVICE_CONTEXT    devCtx       = slot->DevCtx;
    WDFMEMORY                urbMem;
    PURB                     urb;
    PMDL                     xferMdl;
    USHORT                   urbFunction;
    WDFIOTARGET              ioTarget;
    uint32_t                 numPackets;
    WDF_REQUEST_REUSE_PARAMS reuseParams;
    NTSTATUS                 status;
    BOOLEAN                  partialBuilt = FALSE;
    BOOLEAN                  chainedBuilt = FALSE;
    BOOLEAN                  sent;
    uint32_t                 result       = 0U;

    if (Plan->Valid == 0U || devCtx->OutIsochPipe == NULL) {
        return 0U;
    }

    NT_ASSERT(slot->ActiveUrbValid != 0U && slot->PoolIdxInFlight == (uint8_t)Plan->PoolIdx);
    urbMem   = slot->ActiveUrbMem;
    urb      = slot->ActiveUrbPtr;
    ioTarget = devCtx->OutIoTarget;
    NT_ASSERT(urb == NULL || urbMem != NULL);
    if (urb == NULL || ioTarget == NULL) {
        return 0U;
    }

    if (Plan->UseZeroCopy != 0U) {
        PUCHAR mdlBaseVa;
        if (Plan->ShmDmaMdl == NULL) {
            return 0U;
        }
        /*
         * Always derive IoBuildPartialMdl source VAs from the source MDL's
         * own virtual address (SectionSystemVa + 4096 for ASIO; WaveRtKernelVa for
         * WASAPI), never from the non-paged SystemPTE CPU alias ShmKernelVa.
         */
        mdlBaseVa = (PUCHAR)MmGetMdlVirtualAddress(Plan->ShmDmaMdl);
        if (Plan->UseChainedMdl != 0U) {
            IoBuildPartialMdl(
                Plan->ShmDmaMdl,
                slot->PartialMdl,
                mdlBaseVa + Plan->ZeroCopyByteOffset,
                Plan->FirstBytes
            );
            IoBuildPartialMdl(
                Plan->ShmDmaMdl,
                slot->PartialMdl2,
                mdlBaseVa,
                Plan->SecondBytes
            );
            slot->PartialMdl->Next  = slot->PartialMdl2;
            slot->PartialMdl2->Next = NULL;
            partialBuilt            = TRUE;
            chainedBuilt            = TRUE;
            xferMdl                 = slot->PartialMdl;
            urbFunction             = URB_FUNCTION_ISOCH_TRANSFER_USING_CHAINED_MDL;
        } else {
            IoBuildPartialMdl(
                Plan->ShmDmaMdl,
                slot->PartialMdl,
                mdlBaseVa + Plan->ZeroCopyByteOffset,
                Plan->TotalBytes
            );
            slot->PartialMdl->Next = NULL;
            partialBuilt           = TRUE;
            chainedBuilt           = FALSE;
            xferMdl                = slot->PartialMdl;
            urbFunction            = URB_FUNCTION_ISOCH_TRANSFER;
        }
    } else {
        xferMdl     = slot->DmaMdl;
        urbFunction = URB_FUNCTION_ISOCH_TRANSFER;
    }

    /* IsoPacket[0..numPackets-1] already populated in 1 pass during Prepare */
    numPackets = Plan->NumPackets;
    urb->UrbHeader.Function = urbFunction;
    urb->UrbHeader.Status   = 0;

    urb->UrbIsochronousTransfer.TransferFlags        = Plan->TransferFlags;
    urb->UrbIsochronousTransfer.TransferBufferLength = Plan->TotalBytes;
    urb->UrbIsochronousTransfer.TransferBufferMDL    = xferMdl;
    urb->UrbIsochronousTransfer.StartFrame           = Plan->StartFrame;
    urb->UrbIsochronousTransfer.ErrorCount           = 0;

    NT_ASSERT(Plan->TotalFrames <= 0xFFFFU);
    NT_ASSERT(numPackets <= 255U);
    NT_ASSERT(Plan->UrbMs <= 255U);
    NT_ASSERT(slot->UrbMsInFlight == (uint8_t)Plan->UrbMs);
    slot->SubmittedFrames  = (uint16_t)Plan->TotalFrames;
    slot->SubmittedPackets = (uint8_t)numPackets;
    slot->UsedPreroll      = Plan->IsPreroll;
    slot->UsedPostroll     = Plan->IsPostroll;

    NuddcInitRequestReuseParamsNoXmm(&reuseParams);
    status = WdfRequestReuse(slot->Request, &reuseParams);
    if (!NT_SUCCESS(status)) {
        if (partialBuilt) {
            NuddcCleanupPartialMdls(slot, chainedBuilt);
        }
        return 0U;
    }

    status = WdfUsbTargetPipeFormatRequestForUrb(
        devCtx->OutIsochPipe,
        slot->Request,
        urbMem,
        NULL
    );
    if (!NT_SUCCESS(status)) {
        if (chainedBuilt &&
            NuddcIsChainedMdlRejectStatus(status, USBD_STATUS_SUCCESS)) {
            result = NUDDC_DISPATCH_CHAINED_INVALID;
        }
        if (partialBuilt) {
            NuddcCleanupPartialMdls(slot, chainedBuilt);
        }
        return result;
    }

    WdfRequestSetCompletionRoutine(slot->Request, NuddcOutUrbCompletion, slot);

    /*
     * Every caller holds either the completion execution pin or RunningBiasActive
     * PLUS this slot's active ref (TotalActiveUrbCount >= 2 invariant), eliminating
     * redundant inner InterlockedIncrement/InterlockedDecrement around WdfRequestSend.
     * Stamp current stack pointer before send for 0-call sync-recursion detection.
     */
    NT_ASSERT(ReadNoFence(&devCtx->Hot->DrainLine.TotalActiveUrbCount) >= 2L);
    slot->SubmitSp           = (ULONG_PTR)&sent;
    slot->SyncRecursionDepth = ParentSyncDepth;
    sent = WdfRequestSend(
        slot->Request,
        ioTarget,
        WDF_NO_SEND_OPTIONS
    );

    if (sent) {
        return NUDDC_DISPATCH_SENT;
    }

    if (chainedBuilt) {
        NTSTATUS reqStatus = WdfRequestGetStatus(slot->Request);
        if (NuddcIsChainedMdlRejectStatus(reqStatus, urb->UrbHeader.Status)) {
            result = NUDDC_DISPATCH_CHAINED_INVALID;
        }
    }
    if (partialBuilt) {
        /* Completion routine will NOT run when WdfRequestSend returns FALSE */
        NuddcCleanupPartialMdls(slot, chainedBuilt);
    }
    return result;
}
#pragma code_seg()

/* =========================================================================
 * Feedback IN URB Preparation (Inside SpinLock), Dispatch & Completion
 * - Mandatory 16 ms deduplication in contiguous mode (true 62.5 Hz)
 * - Sparse 1-pkt 16 ms Explicit-StartFrame FB IN coalesced to OUT_end + 1
 * - Single pktLen==0 phase hop + 3-way auto-fallback + merged SpinLock
 * ========================================================================= */

/* Outlined cold helper: deduplicated FB Explicit-StartFrame peer-clearance seed (0 DIVs in hot path) */
static __declspec(noinline) void
NuddcSeedExplicitFbFrameLockedCold(
    _In_ PNUDDC_HOT_RUNTIME Hot,
    _In_ PNUDDC_FB_URB_SLOT Slot
)
{
    PNUDDC_STREAM_ENGINE eng             = &Hot->Engine;
    BOOLEAN              peerAsapActive  = FALSE;
    uint32_t             peerAsapMs      = 0U;
    BOOLEAN              hasPeerExplicit = FALSE;
    uint32_t             peerEndFrame    = 0U;
    uint32_t             sIdx;
    uint32_t             stepMs          = eng->ActiveTuning.EffectiveUrbMs;
    uint32_t             candidate       = eng->NextOutStartFrame;

    if (stepMs == 0U) {
        stepMs = 1U;
    }

    for (sIdx = 0U; sIdx < NUDDC_FB_URB_SLOTS; ++sIdx) {
        PNUDDC_FB_URB_SLOT other = &Hot->FbSlots[sIdx];
        if (other == Slot || other->InUse == 0U) {
            continue;
        }
        if (other->UsedExplicitFrame == 0U) {
            peerAsapActive = TRUE;
            if (other->FbMsInFlight > peerAsapMs) {
                peerAsapMs = other->FbMsInFlight;
            }
        } else {
            uint32_t endF = other->StartFrameInFlight + other->FbMsInFlight;
            if (!hasPeerExplicit || (int32_t)(endF - peerEndFrame) > 0) {
                peerEndFrame    = endF;
                hasPeerExplicit = TRUE;
            }
        }
    }

    if (peerAsapActive) {
        uint32_t clearance = peerAsapMs + 4U;
        uint32_t steps     = (clearance + stepMs - 1U) / stepMs;
        candidate += steps * stepMs;
    }
    if (hasPeerExplicit) {
        uint32_t guardSteps = 0U;
        while ((int32_t)(candidate - peerEndFrame) < 0 && guardSteps < 64U) {
            candidate += stepMs;
            guardSteps++;
        }
    }

    eng->NextFbStartFrame = candidate;
    eng->FbFrameSeeded    = 1U;
}

#pragma code_seg(".text$02hot")
_Success_(return != FALSE)
static BOOLEAN
NuddcPrepareFbSlotLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ PNUDDC_FB_URB_SLOT Slot,
    _In_ BOOLEAN ForceAsap,
    _Out_ NUDDC_FB_SUBMIT_PLAN* Plan
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    uint32_t             fbMs;
    uint32_t             fbPoolIdx = 0U;
    uint32_t             numPackets;
    uint32_t             startFrame = 0U;
    ULONG                transferFlags;
    uint8_t              usedExplicit = 0U;
    uint8_t              useSparse    = 0U;
    BOOLEAN              wantSparse;

    Plan->Valid         = 0U;
    Plan->UseSparse1Pkt = 0U;
    Plan->Slot          = Slot;

    if (DevCtx->FbIsochPipe == NULL || eng->PoolFbVariants == 0U) {
        return FALSE;
    }

    wantSparse = ((eng->ActiveTuning.ExtFlags & NUDDC_EXT_REQ_FB_SPARSE_1PKT) != 0U) &&
                 (eng->ActiveTuning.StartMode == NUDDC_START_EXPLICIT_FRAME) &&
                 (eng->ActiveTuning.FbPhaseAlign != 0U) &&
                 (eng->FbSparseFallbackLatched == 0U) &&
                 (!ForceAsap) &&
                 (Slot->SparseUrbMem != NULL) &&
                 (Slot->SparseUrbPtr != NULL);

    if (wantSparse && eng->ExplicitFrameSeeded != 0U) {
        /* Sparse 1-packet 16 ms Explicit-StartFrame FB IN coalesced to OUT URB end frame */
        if (eng->FbFrameSeeded == 0U) {
            NuddcSeedExplicitFbFrameLockedCold(hot, Slot);
        }

        transferFlags          = USBD_TRANSFER_DIRECTION_IN;
        startFrame             = eng->NextFbStartFrame;
        eng->NextFbStartFrame += NUDDC_FB_SPARSE_STRIDE_MS; /* 16 ms stride (62.5 Hz) */
        usedExplicit           = 1U;
        useSparse              = 1U;
        fbMs                   = NUDDC_FB_SPARSE_STRIDE_MS;
        numPackets             = 1U;
        eng->FbSparseActive    = 1U;
    } else {
        /* Contiguous FB IN (4 / 8 / 16 ms; completion deduplicates strictly to 16 ms = 62.5 Hz) */
        eng->FbSparseActive = 0U;

        fbMs      = eng->ActiveTuning.EffectiveFbUrbMs;
        fbPoolIdx = NuddcFbUrbMsToPoolIndex(fbMs);
        if (fbPoolIdx >= (uint32_t)eng->PoolFbVariants) {
            fbPoolIdx = (uint32_t)eng->PoolFbVariants - 1U;
        }
        numPackets = kFbPacketsPerVariant[fbPoolIdx];
        fbMs       = numPackets;

        if (eng->ActiveTuning.FbPhaseAlign != 0U &&
            eng->ActiveTuning.StartMode == NUDDC_START_EXPLICIT_FRAME &&
            !ForceAsap) {
            if (eng->FbFrameSeeded == 0U && eng->ExplicitFrameSeeded != 0U) {
                NuddcSeedExplicitFbFrameLockedCold(hot, Slot);
            }
            if (eng->FbFrameSeeded != 0U) {
                transferFlags          = USBD_TRANSFER_DIRECTION_IN;
                startFrame             = eng->NextFbStartFrame;
                eng->NextFbStartFrame += numPackets; /* bInterval=4 => 1 packet = 1 ms frame */
                usedExplicit           = 1U;
            } else {
                transferFlags = USBD_TRANSFER_DIRECTION_IN | USBD_START_ISO_TRANSFER_ASAP;
                startFrame    = 0U;
                usedExplicit  = 0U;
            }
        } else {
            transferFlags      = USBD_TRANSFER_DIRECTION_IN | USBD_START_ISO_TRANSFER_ASAP;
            startFrame         = 0U;
            usedExplicit       = 0U;
            eng->FbFrameSeeded = 0U;
        }
    }

    NT_ASSERT(fbMs <= 255U);
    NT_ASSERT(numPackets <= 255U);
    Slot->FbMsInFlight       = (uint8_t)fbMs;
    Slot->SubmittedPackets   = (uint8_t)numPackets;
    Slot->StartFrameInFlight = startFrame;
    Slot->UsedExplicitFrame  = usedExplicit;
    Slot->UsedSparse1Pkt     = useSparse;
    Slot->PoolIdxInFlight    = (uint8_t)fbPoolIdx;

    Plan->FbMs          = fbMs;
    Plan->NumPackets    = numPackets;
    Plan->PoolIdx       = fbPoolIdx;
    Plan->StartFrame    = startFrame;
    Plan->TransferFlags = transferFlags;
    Plan->UseSparse1Pkt = useSparse;
    Plan->Valid         = 1U;
    return TRUE;
}

static BOOLEAN
NuddcDispatchPreparedFbSlot(
    _In_ const NUDDC_FB_SUBMIT_PLAN* Plan,
    _In_ uint8_t ParentSyncDepth
)
{
    PNUDDC_FB_URB_SLOT       slot   = Plan->Slot;
    PNUDDC_DEVICE_CONTEXT    devCtx = slot->DevCtx;
    WDFMEMORY                urbMem;
    PURB                     urb;
    WDFIOTARGET              fbIoTarget;
    WDF_REQUEST_REUSE_PARAMS reuseParams;
    NTSTATUS                 status;
    BOOLEAN                  sent;

    if (Plan->Valid == 0U || devCtx->FbIsochPipe == NULL) {
        return FALSE;
    }

    fbIoTarget = devCtx->FbIoTarget;
    if (fbIoTarget == NULL) {
        return FALSE;
    }

    /*
     * Length, Function, PipeHandle, TransferBuffer, TransferBufferMDL,
     * UrbLink, NumberOfPackets, and static IsoPacket[i].Offset are pre-initialized once in
     * NuddcStreamAllocPools. Restore TransferBufferLength (xHCI mutates it on short/0-byte IN)
     * and clear per-packet Length/Status with zero per-DPC imul loop!
     */
    {
        uint32_t numPackets;
        uint32_t xferBytes;
        uint32_t i;

        if (Plan->UseSparse1Pkt != 0U) {
            numPackets = 1U;
            xferBytes  = slot->PacketStrideBytes;
            urbMem     = slot->SparseUrbMem;
            urb        = slot->SparseUrbPtr;
        } else {
            numPackets = Plan->NumPackets;
            xferBytes  = numPackets * slot->PacketStrideBytes;
            if (xferBytes > slot->DmaBufBytes || Plan->PoolIdx >= NUDDC_FB_SIZE_VARIANTS) {
                return FALSE;
            }
            urbMem     = slot->UrbMem[Plan->PoolIdx];
            urb        = slot->UrbPtr[Plan->PoolIdx];
        }
        if (urb == NULL || urbMem == NULL) {
            return FALSE;
        }
        urb->UrbHeader.Status                            = 0;
        urb->UrbIsochronousTransfer.TransferFlags        = Plan->TransferFlags;
        urb->UrbIsochronousTransfer.TransferBufferLength = xferBytes;
        urb->UrbIsochronousTransfer.StartFrame           = Plan->StartFrame;
        urb->UrbIsochronousTransfer.ErrorCount           = 0;
        for (i = 0U; i < numPackets; ++i) {
            urb->UrbIsochronousTransfer.IsoPacket[i].Length = 0;
            urb->UrbIsochronousTransfer.IsoPacket[i].Status = 0;
        }
    }

    NuddcInitRequestReuseParamsNoXmm(&reuseParams);
    status = WdfRequestReuse(slot->Request, &reuseParams);
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }

    status = WdfUsbTargetPipeFormatRequestForUrb(
        devCtx->FbIsochPipe,
        slot->Request,
        urbMem,
        NULL
    );
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }

    WdfRequestSetCompletionRoutine(slot->Request, NuddcFbUrbCompletion, slot);

    /* Caller holds completion execution pin or RunningBiasActive + slot ref (>= 2) */
    NT_ASSERT(ReadNoFence(&devCtx->Hot->DrainLine.TotalActiveUrbCount) >= 2L);
    slot->SubmitSp           = (ULONG_PTR)&sent;
    slot->SyncRecursionDepth = ParentSyncDepth;
    sent = WdfRequestSend(
        slot->Request,
        fbIoTarget,
        WDF_NO_SEND_OPTIONS
    );
    return sent;
}
#pragma code_seg()

/* Compact stack carrier for cold FB completion fault & recovery helpers (cuts 13-arg stack marshaling) */
typedef struct _NUDDC_FB_ERR_OUT {
    PKEVENT AsioErrEvent;
    LONG    StreamState;
    LONG    OwnerOnErr;
    BOOLEAN WakeUserOnErr;
    BOOLEAN ForceAsap;
} NUDDC_FB_ERR_OUT;

/* Outlined cold helper: transition stream cleanly into NUDDC_STATE_ERROR under SpinLock (4 reg args) */
_IRQL_requires_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcEnterAsyncErrorLockedCold(
    _In_        PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_        LONG Owner,
    _In_opt_    NUDDC_SHM_HEADER* Hdr,
    _Inout_opt_ NUDDC_WAVERT_EVENT_PACK* WaveRtPack
)
{
    WriteRelease(&DevCtx->StreamState, NUDDC_STATE_ERROR);
    if (Hdr != NULL) {
        WriteRelease((volatile LONG*)&Hdr->Consumer.StreamState, NUDDC_STATE_ERROR);
    }
    if (NuddcShouldLatchWasapiFaultOnError((int32_t)Owner) != 0) {
        DevCtx->Ks.StreamFaulted = 1U;
    }
    if (Owner == NUDDC_OWNER_WASAPI && WaveRtPack != NULL && WaveRtPack->Count == 0U) {
        NuddcCaptureWaveRtEventsLocked(&DevCtx->Ks, WaveRtPack);
    }
    if (DevCtx->ErrorCleanupWorkItem != NULL) {
        WdfWorkItemEnqueue(DevCtx->ErrorCleanupWorkItem);
    }
}

/*
 * Outlined cold fault handler for Feedback IN loss (fatal I/O, low stack, or
 * both FB slots retired while RUNNING). Prevents silent open-loop clock drift
 * while keeping hot NuddcFbUrbCompletion compact.
 */
_IRQL_requires_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcFailStreamOnFbLossLockedCold(
    _In_     PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_opt_ NUDDC_SHM_HEADER*     Hdr,
    _Inout_  NUDDC_FB_ERR_OUT*     ErrOut
)
{
    PNUDDC_STREAM_ENGINE eng = &DevCtx->Hot->Engine;

    NuddcPacingClearCrystalLock(&eng->Pacing);
    if (ErrOut->StreamState == NUDDC_STATE_RUNNING) {
        ErrOut->OwnerOnErr = ReadAcquire(&DevCtx->ActiveStreamOwner);
        NuddcEnterAsyncErrorLockedCold(DevCtx, ErrOut->OwnerOnErr, Hdr, NULL);
        ErrOut->StreamState = NUDDC_STATE_ERROR;
        if (ErrOut->OwnerOnErr == NUDDC_OWNER_WASAPI) {
            NuddcKsPublishPosSnapLocked(DevCtx, FALSE);
        } else if (ErrOut->OwnerOnErr == NUDDC_OWNER_ASIO &&
                   ErrOut->AsioErrEvent == NULL &&
                   DevCtx->Shm.NotifyEvent != NULL) {
            /* Safe without ObRef: NuddcFbUrbCompletion holds +1 TotalActiveUrbCount execution pin
             * past KeSetEvent, and NuddcEvtFileCleanup drains AllUrbsDrainedEvent before ObDeref. */
            ErrOut->AsioErrEvent = DevCtx->Shm.NotifyEvent;
        }
        ErrOut->WakeUserOnErr = TRUE;
    }
}

/* Outlined cold FB completion error & sparse-fallback classifier under SpinLock (5 args) */
C_ASSERT(sizeof(USBD_STATUS) == sizeof(int32_t));
C_ASSERT(!USBD_SUCCESS(USBD_STATUS_BAD_START_FRAME));
C_ASSERT(USBD_SUCCESS(USBD_STATUS_SUCCESS));

_IRQL_requires_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcHandleFbErrorLockedCold(
    _In_    PNUDDC_FB_URB_SLOT Slot,
    _In_    NTSTATUS           IoStatus,
    _In_    USBD_STATUS        UrbStatus,
    _In_    uint32_t           ErrCtxFlags,
    _Inout_ NUDDC_FB_ERR_OUT*  ErrOut
)
{
    PNUDDC_DEVICE_CONTEXT devCtx     = Slot->DevCtx;
    PNUDDC_STREAM_ENGINE  eng        = &devCtx->Hot->Engine;
    BOOLEAN               wasSparse  = ((ErrCtxFlags & NUDDC_FB_ERR_CTX_WAS_SPARSE) != 0U) ? TRUE : FALSE;
    BOOLEAN               lowStack   = ((ErrCtxFlags & NUDDC_FB_ERR_CTX_LOW_STACK) != 0U) ? TRUE : FALSE;
    BOOLEAN               isBadStart = (UrbStatus == USBD_STATUS_BAD_START_FRAME) ? TRUE : FALSE;
    BOOLEAN               isFatalIo  = (!NT_SUCCESS(IoStatus) && NuddcIsFatalUsbIoStatus(IoStatus)) ? TRUE : FALSE;

    if (ErrOut->StreamState != NUDDC_STATE_RUNNING &&
        (IoStatus == STATUS_CANCELLED || UrbStatus == USBD_STATUS_CANCELED)) {
        /* Intentional stop-drain URB cancellation after ERROR: do not pollute FeedbackInvalidCount or LastUsbdStatus */
        return;
    }

    if (NuddcShouldLatchFbUsbdStatus((int32_t)UrbStatus) != 0) {
        eng->LastUsbdStatus = (uint32_t)UrbStatus;
    }

    if (wasSparse && ErrOut->StreamState == NUDDC_STATE_RUNNING && !isFatalIo) {
        NuddcLatchOffSparseFbLocked(eng, isBadStart ? FALSE : TRUE);
    }
    eng->ConsecutiveFbErrors++;
    eng->Pacing.FeedbackInvalidCount++;

    if (isFatalIo || lowStack) {
        NuddcFailStreamOnFbLossLockedCold(devCtx, NuddcGetActiveAsioHdrLocked(devCtx), ErrOut);
    } else {
        if (eng->ConsecutiveFbErrors >= NUDDC_MAX_CONSEC_URB_ERRS &&
            ErrOut->StreamState == NUDDC_STATE_RUNNING &&
            Slot->ReplenishFailCount < 255U) {
            Slot->ReplenishFailCount++;
        }
        if (isBadStart) {
            eng->FbFrameSeeded = 0U;
            if (eng->ConsecutiveFbErrors >= 2U || !devCtx->HasBusInterface) {
                ErrOut->ForceAsap = TRUE;
            }
        }
    }
}

/* Outlined cold FB dispatch-fail recovery (removes 2nd SpinLock pair from hot NuddcFbUrbCompletion) */
_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcHandleFbDispatchFailCold(
    _In_    PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_    PNUDDC_FB_URB_SLOT    Slot,
    _In_    BOOLEAN               IsReplenish,
    _Inout_ NUDDC_FB_ERR_OUT*     ErrOut
)
{
    PNUDDC_HOT_RUNTIME hot = DevCtx->Hot;
    BOOLEAN            atDpc;
    KIRQL              oldIrql;

    atDpc = NuddcAcquireEngineLock(&hot->LockLine.SpinLock, &oldIrql);
    Slot->InUse             = 0U;
    Slot->UsedExplicitFrame = 0U;
    Slot->UsedSparse1Pkt    = 0U;
    ErrOut->StreamState     = ReadAcquire(&DevCtx->StreamState);
    if (IsReplenish &&
        ErrOut->StreamState == NUDDC_STATE_RUNNING &&
        Slot->ReplenishFailCount < 255U) {
        Slot->ReplenishFailCount++;
    }
    if (ErrOut->StreamState == NUDDC_STATE_RUNNING &&
        hot->FbSlots[0].InUse == 0U &&
        hot->FbSlots[1].InUse == 0U) {
        NuddcFailStreamOnFbLossLockedCold(DevCtx, NuddcGetActiveAsioHdrLocked(DevCtx), ErrOut);
    }
    NuddcReleaseEngineLock(&hot->LockLine.SpinLock, atDpc, oldIrql);
}

/* Outlined cold FB peer replenishment inside SpinLock (M-1: bounded retries, 0 CL1 touch in steady state) */
_IRQL_requires_(DISPATCH_LEVEL)
_Success_(return != FALSE)
static __declspec(noinline) BOOLEAN
NuddcTryReplenishPeerFbSlotLockedCold(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_  PNUDDC_FB_URB_SLOT    ActiveSlot,
    _In_  BOOLEAN               ForceAsap,
    _Out_ NUDDC_FB_SUBMIT_PLAN* OutPeerPlan
)
{
    PNUDDC_HOT_RUNTIME hot            = DevCtx->Hot;
    PNUDDC_FB_URB_SLOT peer           = (ActiveSlot == &hot->FbSlots[0])
                                      ? &hot->FbSlots[1]
                                      : &hot->FbSlots[0];
    uint8_t            unusedAsap     = 0U;
    uint8_t            tryReplenish   = 0U;

    NuddcResolveFbSingleSlotPolicy(
        peer->InUse,
        hot->Engine.FbSparseActive,
        ForceAsap ? 1U : 0U,
        peer->ReplenishFailCount,
        (uint8_t)NUDDC_FB_MAX_PEER_REPLENISH_RETRIES,
        &unusedAsap,
        &tryReplenish
    );
    if (tryReplenish == 0U) {
        return FALSE;
    }

    peer->InUse             = 1U;
    peer->UsedExplicitFrame = 0U;
    peer->UsedSparse1Pkt    = 0U;
    if (NuddcPrepareFbSlotLocked(DevCtx, peer, ForceAsap, OutPeerPlan)) {
        InterlockedIncrement(&hot->DrainLine.TotalActiveUrbCount);
        return TRUE;
    }

    peer->InUse             = 0U;
    peer->UsedExplicitFrame = 0U;
    peer->UsedSparse1Pkt    = 0U;
    return FALSE;
}

/* Outlined cold dispatch for replenished peer FB URB outside SpinLock (FALSE => caller releases ref) */
_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) BOOLEAN
NuddcDispatchReplenishedFbCold(
    _In_    PNUDDC_DEVICE_CONTEXT       DevCtx,
    _In_    const NUDDC_FB_SUBMIT_PLAN* PeerPlan,
    _In_    uint8_t                     SyncDepth,
    _Inout_ NUDDC_FB_ERR_OUT*           ErrOut
)
{
    if (NuddcDispatchPreparedFbSlot(PeerPlan, SyncDepth)) {
        return TRUE;
    }
    NuddcHandleFbDispatchFailCold(DevCtx, PeerPlan->Slot, TRUE, ErrOut);
    return FALSE;
}

#pragma code_seg(".text$02hot")
_Use_decl_annotations_
static __declspec(safebuffers) VOID
NuddcFbUrbCompletion(
    WDFREQUEST                     Request,
    WDFIOTARGET                    Target,
    PWDF_REQUEST_COMPLETION_PARAMS Params,
    WDFCONTEXT                     Context
)
{
    PNUDDC_FB_URB_SLOT    slot           = (PNUDDC_FB_URB_SLOT)Context;
    PNUDDC_DEVICE_CONTEXT devCtx         = slot->DevCtx;
    PNUDDC_HOT_RUNTIME    hot            = devCtx->Hot;
    PNUDDC_STREAM_ENGINE  eng            = &hot->Engine;
    NTSTATUS              ioStatus       = Params->IoStatus.Status;
    uint8_t               syncDepth      = 0U;
    BOOLEAN               lowStack       = FALSE;
    BOOLEAN               wasSparse      = (slot->UsedSparse1Pkt != 0U) ? TRUE : FALSE;
    PURB                  urb            = wasSparse
                                         ? slot->SparseUrbPtr
                                         : ((slot->PoolIdxInFlight < NUDDC_FB_SIZE_VARIANTS)
                                                ? slot->UrbPtr[slot->PoolIdxInFlight]
                                                : NULL);
    USBD_STATUS           urbStatus      = (urb != NULL) ? urb->UrbHeader.Status : USBD_STATUS_SUCCESS;
    NUDDC_SHM_HEADER*     hdr            = NULL;
    NUDDC_FB_SUBMIT_PLAN  fbPlan;
    NUDDC_FB_SUBMIT_PLAN  peerPlan;
    NUDDC_FB_ERR_OUT      errOut;
    ULONG_PTR             curSp          = (ULONG_PTR)&fbPlan;
    BOOLEAN               shouldResubmit = FALSE;
    BOOLEAN               hasPeerPlan    = FALSE;
    uint32_t              refsToRelease  = 1U; /* Dedicated +1 completion execution pin */
    BOOLEAN               atDpc;
    KIRQL                 oldIrql;

    UNREFERENCED_PARAMETER(Request);
    UNREFERENCED_PARAMETER(Target);

    errOut.AsioErrEvent  = NULL;
    errOut.OwnerOnErr    = NUDDC_OWNER_NONE;
    errOut.WakeUserOnErr = FALSE;
    errOut.ForceAsap     = FALSE;

    /*
     * Hold a dedicated +1 execution pin on TotalActiveUrbCount from entry
     * until the very last line before return so AllUrbsDrainedEvent can NEVER fire
     * while this FB completion DPC is still running.
     */
    InterlockedIncrement(&hot->DrainLine.TotalActiveUrbCount);

    /* Zero-call sync-recursion guard (falls back to IoGetRemainingStackSize only at depth >= 4) */
    if (slot->SubmitSp > curSp && (slot->SubmitSp - curSp) < 8192U) {
        syncDepth = (slot->SyncRecursionDepth < 255U)
                  ? (uint8_t)(slot->SyncRecursionDepth + 1U)
                  : 255U;
        if (syncDepth >= 4U) {
            lowStack = NuddcCheckLowStackCold();
        }
    }

    fbPlan.Valid = 0U;

    /* --- SINGLE MERGED SPINLOCK HOLD (completion + dedup/fallback + next FB plan prep) --- */
    atDpc              = NuddcAcquireEngineLock(&hot->LockLine.SpinLock, &oldIrql);
    hdr                = NuddcGetActiveAsioHdrLocked(devCtx);
    errOut.StreamState = ReadAcquire(&devCtx->StreamState);

    if (errOut.StreamState == NUDDC_STATE_STOPPING) {
        /* Intentional stop-drain completion/cancellation: never inflate FeedbackInvalidCount or latch off sparse FB */
    } else if (NT_SUCCESS(ioStatus) && USBD_SUCCESS(urbStatus)) {
        eng->ConsecutiveFbErrors = 0U;
        if (errOut.StreamState == NUDDC_STATE_RUNNING && urb != NULL) {
            if (wasSparse) {
                /* Sparse 1-packet 16 ms FB IN completion (with 3-way auto-fallback) */
                USBD_STATUS pktStatus = urb->UrbIsochronousTransfer.IsoPacket[0].Status;
                ULONG       pktLen    = urb->UrbIsochronousTransfer.IsoPacket[0].Length;
                ULONG       pktOff    = urb->UrbIsochronousTransfer.IsoPacket[0].Offset;

                if (!USBD_SUCCESS(pktStatus)) {
                    /* Fallback trigger (b): IsoPacket[0].Status != USBD_STATUS_SUCCESS */
                    eng->Pacing.FeedbackInvalidCount++;
                    NuddcLatchOffSparseFbLocked(eng, TRUE);
                } else if (pktLen == 4UL) {
                    if (pktOff == 0UL) {
                        /* Direct 4B LE load at 64B-aligned base (DmaBufBytes >= 64 invariant; 0 Spectre lfence) */
                        uint32_t rawFb = *(const uint32_t*)slot->DmaBuf;
                        eng->FbSparseConsecZeroLen = 0U;
                        NuddcCommitFeedbackSampleLocked(devCtx, hdr, rawFb);
                    } else {
                        NuddcHandleSparseFbOffsetCold(hdr, slot, pktOff);
                    }
                } else if (pktLen == 0UL) {
                    NuddcHandleSparseFbZeroLenLockedCold(eng, slot->StartFrameInFlight);
                } else {
                    eng->Pacing.FeedbackInvalidCount++;
                }
            } else {
                /* Contiguous multi-pkt 16 ms deduplication outlined into cold helper */
                NuddcProcessContiguousFbLockedCold(hdr, slot, urb);
            }
        }
    } else {
        uint32_t errCtxFlags = (wasSparse ? NUDDC_FB_ERR_CTX_WAS_SPARSE : 0U) |
                               (lowStack  ? NUDDC_FB_ERR_CTX_LOW_STACK  : 0U);
        NuddcHandleFbErrorLockedCold(slot, ioStatus, urbStatus, errCtxFlags, &errOut);
    }

    if (errOut.StreamState == NUDDC_STATE_RUNNING &&
        ReadAcquire(&devCtx->HardwarePresent) != 0 &&
        !lowStack &&
        eng->ConsecutiveFbErrors < NUDDC_MAX_CONSEC_URB_ERRS) {
        /* Constant-offset check: 0 variable indexing -> 0 Spectre lfence in .text$02hot */
        BOOLEAN peerMissing = (hot->FbSlots[0].InUse == 0U || hot->FbSlots[1].InUse == 0U)
                            ? TRUE : FALSE;
        if (peerMissing && eng->FbSparseActive == 0U) {
            errOut.ForceAsap = TRUE;
        }
        if (NuddcPrepareFbSlotLocked(devCtx, slot, errOut.ForceAsap, &fbPlan)) {
            shouldResubmit = TRUE;
            if (peerMissing) {
                hasPeerPlan = NuddcTryReplenishPeerFbSlotLockedCold(
                    devCtx,
                    slot,
                    errOut.ForceAsap,
                    &peerPlan
                );
            }
        }
    }
    if (!shouldResubmit) {
        slot->InUse             = 0U;
        slot->UsedExplicitFrame = 0U;
        slot->UsedSparse1Pkt    = 0U;
        if (errOut.StreamState == NUDDC_STATE_RUNNING &&
            hot->FbSlots[0].InUse == 0U &&
            hot->FbSlots[1].InUse == 0U) {
            NuddcFailStreamOnFbLossLockedCold(devCtx, hdr, &errOut);
        }
    }

    NuddcReleaseEngineLock(&hot->LockLine.SpinLock, atDpc, oldIrql);

    if (shouldResubmit) {
        if (!NuddcDispatchPreparedFbSlot(&fbPlan, syncDepth)) {
            NuddcHandleFbDispatchFailCold(devCtx, slot, FALSE, &errOut);
            refsToRelease++; /* Failed resubmit: release slot ref as well as execution pin */
        }
        if (hasPeerPlan &&
            !NuddcDispatchReplenishedFbCold(devCtx, &peerPlan, syncDepth, &errOut)) {
            refsToRelease++; /* Failed peer replenish: release peer ref */
        }
        /* On dispatch success, slot's 1 ref transferred to resubmitted FB URB;
         * execution pin (refsToRelease == 1) remains held until final release below. */
    } else {
        refsToRelease++; /* Retired slot: release slot ref as well as execution pin */
    }

    if (errOut.WakeUserOnErr) {
        if (errOut.AsioErrEvent != NULL) {
            KeSetEvent(errOut.AsioErrEvent, IO_NO_INCREMENT, FALSE);
        } else if (errOut.OwnerOnErr == NUDDC_OWNER_WASAPI) {
            NuddcKsSignalAllNotifyEvents(devCtx);
        }
    }

    /* Batch release retired slot ref (if any) + execution pin in 1 LOCK XADD */
    NuddcReleaseActiveUrbRefs(hot, refsToRelease);
}
#pragma code_seg()

/* =========================================================================
 * Isoch OUT URB Completion (DISPATCH_LEVEL, Single Merged SpinLock, Zero FPU)
 * ========================================================================= */

/* Outlined cold helper: rare live Queue expansion (7 args; single OutPlan + BOOLEAN return) */
_Success_(return != FALSE)
static __declspec(noinline) BOOLEAN
NuddcTryExpandOutSlotLockedCold(
    _In_     PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_     LONG Owner,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_     uint32_t ExpandPrepFlags,
    _In_     ULONG CurBusFrame,
    _Out_    NUDDC_OUT_SUBMIT_PLAN* OutPlan,
    _Inout_  PBOOLEAN InOutShouldSignal
)
{
    PNUDDC_HOT_RUNTIME   hot         = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng         = &hot->Engine;
    uint32_t             maxOutSlots = (eng->PoolOutSlots > 0U && eng->PoolOutSlots <= NUDDC_OUT_URB_SLOTS)
                                     ? (uint32_t)eng->PoolOutSlots
                                     : NUDDC_OUT_URB_SLOTS;
    PNUDDC_OUT_URB_SLOT  freeSlot    = NULL;
    uint32_t             i;

    if (eng->ActiveOutCount >= maxOutSlots) {
        return FALSE;
    }

    if (Owner == NUDDC_OWNER_ASIO && Hdr != NULL && eng->PrerollFramesRemaining == 0U) {
        uint32_t nextUrbMs = eng->ActiveTuning.EffectiveUrbMs;
        if (eng->PoolMaxUrbMs > 0U && nextUrbMs > (uint32_t)eng->PoolMaxUrbMs) {
            nextUrbMs = (uint32_t)eng->PoolMaxUrbMs;
        }
        if (eng->AsioUrbRampHoldCount > 0U ||
            !NuddcHasAsioRingHeadroomLockedCold(eng, Hdr, nextUrbMs)) {
            if (DevCtx->Shm.NotifyEvent != NULL &&
                ((uint32_t)ReadAcquire((volatile LONG*)&Hdr->Producer.ProducerFlags) &
                 NUDDC_PROD_FLAG_WAITING) != 0U) {
                *InOutShouldSignal = TRUE;
            }
            return FALSE;
        }
    }

    for (i = 0U; i < maxOutSlots; ++i) {
        if (hot->OutSlots[i].InUse == 0U) {
            freeSlot = &hot->OutSlots[i];
            break;
        }
    }
    if (freeSlot == NULL) {
        return FALSE;
    }

    freeSlot->InUse = 1U;
    eng->ActiveOutCount++;
    if (NuddcPrepareOutSlotLocked(
            Owner,
            Hdr,
            freeSlot,
            ExpandPrepFlags,
            CurBusFrame,
            0LL,
            OutPlan,
            InOutShouldSignal)) {
        InterlockedIncrement(&hot->DrainLine.TotalActiveUrbCount);
        return TRUE;
    }

    NuddcResetOutSlotLocked(hot, freeSlot);
    NuddcPublishAsioSafeReadAndTimingSeqLockedCold(hot, Hdr, NUDDC_PUB_FLAG_SAFE_READ, 0ULL);
    return FALSE;
}

/* Outlined cold helper: rare xHCI QueryBusTime MMIO read (>=0: 32-bit bus frame, <0: failed) */
static __declspec(noinline) int64_t
NuddcQueryBusTimeCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    ULONG busFrame = 0UL;

    if (NT_SUCCESS(DevCtx->BusInterface.QueryBusTime(
            DevCtx->BusInterface.BusContext, &busFrame))) {
        return (int64_t)(uint64_t)busFrame;
    }
    return -1LL;
}

/* Outlined cold helper: rare OUT URB error classification inside SpinLock (4 reg args, bitmask return) */
static __declspec(noinline) uint32_t
NuddcClassifyOutErrorLockedCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN IsFatalIo,
    _In_ BOOLEAN LowStack,
    _In_ BOOLEAN IsBadStart
)
{
    PNUDDC_STREAM_ENGINE eng = &DevCtx->Hot->Engine;

    if (IsFatalIo || LowStack) {
        return NUDDC_OUT_ERR_STOP_STREAM;
    }
    if (IsBadStart) {
        eng->BadStartFrameCount++;
        eng->ConsecutiveBadStartFrames++;
        eng->ExplicitFrameSeeded = 0U;
        eng->FbFrameSeeded       = 0U;
        if (eng->ConsecutiveBadStartFrames >= NUDDC_MAX_CONSEC_BAD_START) {
            return NUDDC_OUT_ERR_STOP_STREAM;
        }
        /* After 4 consecutive BAD_START_FRAMEs (even after margin widening),
         * fall back to ASAP even when HasBusInterface == TRUE so high-IST USB4/hub
         * controllers keep streaming cleanly instead of faulting into ERROR. */
        if (!DevCtx->HasBusInterface || eng->ConsecutiveBadStartFrames >= 4U) {
            return NUDDC_OUT_ERR_FORCE_ASAP;
        }
        return 0U;
    }

    {
        uint32_t effUrbMs = eng->ActiveTuning.EffectiveUrbMs;
        uint32_t limit;
        if (eng->PoolMaxUrbMs > 0U && effUrbMs > (uint32_t)eng->PoolMaxUrbMs) {
            effUrbMs = (uint32_t)eng->PoolMaxUrbMs;
        }
        limit = NuddcCalcMaxConsecOutErrors(effUrbMs);
        if (limit < NUDDC_MAX_CONSEC_URB_ERRS) {
            limit = NUDDC_MAX_CONSEC_URB_ERRS;
        }
        eng->ConsecutiveOutErrors++;
        return (eng->ConsecutiveOutErrors >= limit)
             ? NUDDC_OUT_ERR_STOP_STREAM
             : 0U;
    }
}

#pragma code_seg(".text$01hot")
_Use_decl_annotations_
static __declspec(safebuffers) VOID
NuddcOutUrbCompletion(
    WDFREQUEST                     Request,
    WDFIOTARGET                    Target,
    PWDF_REQUEST_COMPLETION_PARAMS Params,
    WDFCONTEXT                     Context
)
{
    PNUDDC_OUT_URB_SLOT     slot                = (PNUDDC_OUT_URB_SLOT)Context;
    PNUDDC_DEVICE_CONTEXT   devCtx              = slot->DevCtx;
    PNUDDC_HOT_RUNTIME      hot                 = devCtx->Hot;
    PNUDDC_STREAM_ENGINE    eng                 = &hot->Engine;
    LARGE_INTEGER           qpcStart            = KeQueryPerformanceCounter(NULL);
    NTSTATUS                ioStatus            = Params->IoStatus.Status;
    BOOLEAN                 isFatalIo           = (!NT_SUCCESS(ioStatus) && NuddcIsFatalUsbIoStatus(ioStatus)) ? TRUE : FALSE;
    uint8_t                 syncDepth           = 0U;
    BOOLEAN                 lowStack            = FALSE;
    BOOLEAN                 wasChained          = (slot->UsedChainedMdl != 0U) ? TRUE : FALSE;
    PURB                    urb                 = slot->ActiveUrbPtr;
    uint32_t                dropped             = 0U;
    USBD_STATUS             urbStatus           = USBD_STATUS_SUCCESS;
    BOOLEAN                 isBadStart          = FALSE;
    BOOLEAN                 stopOnErr           = FALSE;
    BOOLEAN                 forceAsap           = FALSE;
    BOOLEAN                 shouldSignal        = FALSE;
    BOOLEAN                 telemFull           = FALSE;
    int64_t                 busFrameResult      = -1LL;
    NUDDC_OUT_SUBMIT_PLAN   plan0;
    NUDDC_OUT_SUBMIT_PLAN   plan1;
    ULONG_PTR               curSp               = (ULONG_PTR)&plan0;
    uint32_t                planCount           = 0U;
    uint32_t                refsToRelease       = 1U; /* Dedicated +1 completion execution pin */
    NUDDC_WAVERT_EVENT_PACK waveRtPack;
    PKEVENT                 asioNotifyEvent     = NULL;
    BOOLEAN                 wakeWaveRtAfterFail = FALSE;
    LONG                    owner               = NUDDC_OWNER_NONE;
    LONG                    streamState;
    uint32_t                i;
    BOOLEAN                 atDpc;
    KIRQL                   oldIrql;

    UNREFERENCED_PARAMETER(Request);
    UNREFERENCED_PARAMETER(Target);

    waveRtPack.Count = 0U;

    /*
     * Hold a dedicated +1 execution pin on TotalActiveUrbCount from entry
     * until the very last line before return so AllUrbsDrainedEvent can NEVER fire
     * while this OUT completion DPC is still running (even after all prepared plans
     * are dispatched and cancelled/drained before KeSetEvent / TELEM_FULL finishes).
     */
    InterlockedIncrement(&hot->DrainLine.TotalActiveUrbCount);

    /* Zero-call sync-recursion guard (falls back to IoGetRemainingStackSize only at depth >= 4) */
    if (slot->SubmitSp > curSp && (slot->SubmitSp - curSp) < 8192U) {
        syncDepth = (slot->SyncRecursionDepth < 255U)
                  ? (uint8_t)(slot->SyncRecursionDepth + 1U)
                  : 255U;
        if (syncDepth >= 4U) {
            lowStack = NuddcCheckLowStackCold();
        }
    }

    /*
     * Immediately unlink PartialMdl->Next=NULL & prepare PartialMdl(+PartialMdl2)
     * for reuse BEFORE any Drain/Free or subsequent IoBuildPartialMdl.
     */
    if (slot->UsedZeroCopy != 0U) {
        NuddcCleanupPartialMdls(slot, wasChained);
    }

    /* Fast-path ErrorCount == 0 check: skip 64/128-entry IsoPacket[] scan on healthy completions */
    if (urb != NULL) {
        urbStatus = urb->UrbHeader.Status;
        if (urbStatus == USBD_STATUS_BAD_START_FRAME) {
            isBadStart = TRUE;
            dropped    = slot->SubmittedPackets;
        } else if (!NT_SUCCESS(ioStatus) ||
                   !USBD_SUCCESS(urbStatus) ||
                   urb->UrbIsochronousTransfer.ErrorCount != 0UL) {
            dropped = NuddcCountDroppedIsoPacketsCold(urb, slot->SubmittedPackets, ioStatus);
        }
    }

    /*
     * QueryBusTime reads the xHCI MFINDEX PCIe MMIO register.
     * ONLY invoke in Explicit StartFrame mode when re-seeding (0 MMIO reads in steady state).
     * TA-T2-1: Check GPR/hot CL6+CL0 predicates BEFORE cold DevCtx->HasBusInterface (+0xD8).
     */
    if ((isBadStart || eng->ExplicitFrameSeeded == 0U) &&
        eng->ActiveTuning.StartMode == NUDDC_START_EXPLICIT_FRAME &&
        devCtx->HasBusInterface) {
        busFrameResult = NuddcQueryBusTimeCold(devCtx);
    }

    /* --- SINGLE MERGED SPINLOCK HOLD (completion + reclaim + resubmit/expand prep) --- */
    atDpc = NuddcAcquireEngineLock(&hot->LockLine.SpinLock, &oldIrql);

    {
        BOOLEAN           wasPreroll               = (slot->UsedPreroll != 0U) ? TRUE : FALSE;
        BOOLEAN           wasPostroll              = (slot->UsedPostroll != 0U) ? TRUE : FALSE;
        BOOLEAN           submitPostroll           = FALSE;
        uint32_t          completedPresentedFrames = 0U;
        NUDDC_SHM_HEADER* hdr;
        BOOLEAN           dataSourceValid;
        BOOLEAN           isStopCancel;

        owner       = ReadAcquire(&devCtx->ActiveStreamOwner);
        streamState = ReadAcquire(&devCtx->StreamState);
        hdr         = (owner == NUDDC_OWNER_ASIO) ? (NUDDC_SHM_HEADER*)devCtx->Shm.ShmKernelVa : NULL;

        /* Release this slot's Zero-Copy ring reservation & branchless ZcLine entry (ASIO only) */
        slot->UsedZeroCopy       = 0U;
        slot->UsedChainedMdl     = 0U;
        slot->UsedPreroll        = 0U;
        slot->UsedPostroll       = 0U;
        slot->UsedExplicitFrame  = 0U;
        if (owner == NUDDC_OWNER_ASIO) {
            hot->ZcLine.ZcStartFrames[slot->SlotIndex] = ~0ULL;
        }

        /* Runtime circuit-breaker: latch off Chained-MDL on reject status */
        if (wasChained &&
            streamState == NUDDC_STATE_RUNNING &&
            NuddcIsChainedMdlRejectStatus(ioStatus, urbStatus)) {
            eng->ChainedMdlFallbackLatched = 1U;
        }

        /*
         * During NUDDC_STATE_STOPPING, WdfIoTargetPurge sends xHCI Stop Endpoint, which
         * can complete a mid-transfer Isoch URB with STATUS_SUCCESS/ISOCH_REQUEST_FAILED and
         * >=1 aborted IsoPacket[]. Treat any non-clean completion in STOPPING (or post-ERROR
         * cancellation) as an intentional stop-drain cancel so DroppedPacketCount,
         * LastUsbdStatus, and BadStartFrameCount are never polluted.
         */
        isStopCancel = (
            (streamState == NUDDC_STATE_STOPPING &&
             (!NT_SUCCESS(ioStatus) || !USBD_SUCCESS(urbStatus) || dropped > 0U)) ||
            (streamState != NUDDC_STATE_RUNNING &&
             (ioStatus == STATUS_CANCELLED || urbStatus == USBD_STATUS_CANCELED))
        ) ? TRUE : FALSE;

        telemFull = (eng->EffectiveTelemFull != 0U) ? TRUE : FALSE;

        if (!isStopCancel && !wasPostroll) {
            eng->TotalPacketsSent += (uint64_t)slot->SubmittedPackets;
            eng->TotalFramesSent  += (uint64_t)slot->SubmittedFrames;
            eng->LastUsbdStatus    = (uint32_t)urbStatus;

            if (dropped > 0U) {
                eng->DroppedPacketCount += dropped;
            }
            if (lowStack || !NT_SUCCESS(ioStatus) || !USBD_SUCCESS(urbStatus)) {
                uint32_t errFlags = NuddcClassifyOutErrorLockedCold(
                    devCtx,
                    isFatalIo,
                    lowStack,
                    isBadStart
                );
                stopOnErr = ((errFlags & NUDDC_OUT_ERR_STOP_STREAM) != 0U) ? TRUE : FALSE;
                forceAsap = ((errFlags & NUDDC_OUT_ERR_FORCE_ASAP) != 0U) ? TRUE : FALSE;
            } else if (dropped < slot->SubmittedPackets) {
                eng->ConsecutiveBadStartFrames = 0U;
                eng->ConsecutiveOutErrors      = 0U;
            }
        }

        if (hdr != NULL) {
            if (!wasPreroll &&
                !wasPostroll &&
                streamState == NUDDC_STATE_RUNNING &&
                NT_SUCCESS(ioStatus) &&
                USBD_SUCCESS(urbStatus) &&
                !isBadStart) {
                /*
                 * Defer PresentedFrames add + TimingSeq seqlock publish into
                 * NuddcPrepareOutSlotLocked via PrepFlags[15:0] (single SHM->Consumer CL 2 burst
                 * immediately before KeMemoryBarrier); retire / prep-fail cold branches flush
                 * via NuddcPublishAsioSafeReadAndTimingSeqLockedCold.
                 */
                completedPresentedFrames = (uint32_t)slot->SubmittedFrames;
            }
            if (telemFull && !wasPostroll) {
                WriteNoFence((volatile LONG*)&hdr->LiveTelem.DroppedPackets, (LONG)eng->DroppedPacketCount);
            }
        } else if (owner == NUDDC_OWNER_WASAPI) {
            PNUDDC_KS_STATE ks                 = &devCtx->Ks;
            BOOLEAN         shouldSignalWaveRt = FALSE;

            if (!wasPreroll &&
                !wasPostroll &&
                !stopOnErr &&
                !isFatalIo &&
                !isStopCancel &&
                (streamState == NUDDC_STATE_RUNNING ||
                 (streamState == NUDDC_STATE_STOPPING && eng->DrainingPostroll != 0U))) {
                if (NuddcAdvanceWasapiCompletedLocked(
                        ks,
                        slot->SubmittedFrames,
                        (uint64_t)qpcStart.QuadPart) &&
                    streamState == NUDDC_STATE_RUNNING) {
                    shouldSignalWaveRt = TRUE;
                }
            }

            if (stopOnErr) {
                shouldSignalWaveRt = TRUE;
            }

            if (shouldSignalWaveRt && ks->NotifyEventCount > 0U) {
                NuddcCaptureWaveRtEventsLocked(ks, &waveRtPack);
            }
        }

        if (stopOnErr && streamState == NUDDC_STATE_RUNNING) {
            NuddcEnterAsyncErrorLockedCold(devCtx, owner, hdr, NULL);
            streamState = NUDDC_STATE_ERROR;
        }

        dataSourceValid = (owner == NUDDC_OWNER_ASIO)
                        ? (hdr != NULL)
                        : (owner == NUDDC_OWNER_WASAPI &&
                           devCtx->Ks.BufferAttached != 0U &&
                           devCtx->Ks.WaveRtKernelVa != NULL &&
                           devCtx->Ks.BufferFrames > 0U);

        /* Graceful click-free stop post-roll (outlined cold) vs retire vs steady resubmit */
        if (eng->DrainingPostroll != 0U && streamState == NUDDC_STATE_STOPPING) {
            uint32_t postRes = NuddcStepOutPostrollLockedCold(
                slot,
                (stopOnErr || isStopCancel || isFatalIo || lowStack) ? TRUE : FALSE,
                &plan0
            );
            if ((postRes & NUDDC_POSTROLL_SUBMIT) != 0U) {
                planCount      = 1U;
                submitPostroll = TRUE;
            } else {
                if ((postRes & NUDDC_POSTROLL_ABORTED) != 0U) {
                    submitPostroll = TRUE;
                }
                refsToRelease++;
            }
        } else if (stopOnErr ||
                   streamState != NUDDC_STATE_RUNNING ||
                   ReadAcquire(&devCtx->HardwarePresent) == 0 ||
                   !dataSourceValid ||
                   eng->ActiveOutCount > eng->ActiveTuning.EffectiveQueueCount) {
            uint32_t pubFlags = (completedPresentedFrames & NUDDC_PUB_FRAMES_MASK) |
                                ((!wasPostroll && eng->DrainingPostroll == 0U) ? NUDDC_PUB_FLAG_SAFE_READ : 0U);
            slot->InUse = 0U;
            if (eng->ActiveOutCount > 0U) {
                eng->ActiveOutCount--;
            }
            NuddcPublishAsioSafeReadAndTimingSeqLockedCold(
                hot,
                hdr,
                pubFlags,
                (uint64_t)qpcStart.QuadPart
            );
            completedPresentedFrames = 0U;
            refsToRelease++;
        } else {
            BOOLEAN  hasBusFrame = (busFrameResult >= 0LL) ? TRUE : FALSE;
            ULONG    busFrame    = hasBusFrame ? (ULONG)busFrameResult : 0UL;
            uint32_t prepFlags   = completedPresentedFrames |
                                   (forceAsap ? NUDDC_PREP_FLAG_FORCE_ASAP : 0U) |
                                   (hasBusFrame ? NUDDC_PREP_FLAG_HAS_BUS_FRM : 0U);

            /* Prepare current slot resubmission inside the same SpinLock hold (8 args) */
            if (NuddcPrepareOutSlotLocked(
                    owner,
                    hdr,
                    slot,
                    prepFlags,
                    busFrame,
                    qpcStart.QuadPart,
                    &plan0,
                    &shouldSignal)) {
                planCount                = 1U;
                completedPresentedFrames = 0U;
            } else {
                NuddcResetOutSlotLocked(hot, slot);
                NuddcPublishAsioSafeReadAndTimingSeqLockedCold(
                    hot,
                    hdr,
                    NUDDC_PUB_FLAG_SAFE_READ | (completedPresentedFrames & NUDDC_PUB_FRAMES_MASK),
                    (uint64_t)qpcStart.QuadPart
                );
                completedPresentedFrames = 0U;
                refsToRelease++;
            }

            /* Live queue expansion (outlined cold helper: keeps steady-state DPC 0 lfence & 0 CL8 reads) */
            if (eng->ActiveOutCount < eng->ActiveTuning.EffectiveQueueCount) {
                NUDDC_OUT_SUBMIT_PLAN* expPlan = (planCount == 0U) ? &plan0 : &plan1;
                if (NuddcTryExpandOutSlotLockedCold(
                        devCtx,
                        owner,
                        hdr,
                        prepFlags & (NUDDC_PREP_FLAG_FORCE_ASAP | NUDDC_PREP_FLAG_HAS_BUS_FRM),
                        busFrame,
                        expPlan,
                        &shouldSignal)) {
                    planCount++;
                }
            }
        }
        if (completedPresentedFrames != 0U && hdr != NULL) {
            NuddcPublishAsioSafeReadAndTimingSeqLockedCold(
                hot,
                hdr,
                completedPresentedFrames & NUDDC_PUB_FRAMES_MASK,
                (uint64_t)qpcStart.QuadPart
            );
        }
        NT_ASSERT(planCount <= 2U);

        /* If prepare failure left 0 active OUT URBs while RUNNING, fail cleanly into ERROR */
        if (eng->ActiveOutCount == 0U && streamState == NUDDC_STATE_RUNNING) {
            stopOnErr   = TRUE;
            streamState = NUDDC_STATE_ERROR;
            NuddcEnterAsyncErrorLockedCold(devCtx, owner, hdr, &waveRtPack);
        }

        /* Capture ASIO NotifyEvent under SpinLock when signaling is required.
         * Safe without ObRef: NuddcOutUrbCompletion holds +1 TotalActiveUrbCount execution pin
         * past KeSetEvent, and NuddcEvtFileCleanup drains AllUrbsDrainedEvent before ObDeref. */
        if (owner == NUDDC_OWNER_ASIO &&
            !submitPostroll &&
            !wasPostroll &&
            (shouldSignal || stopOnErr) &&
            devCtx->Shm.NotifyEvent != NULL) {
            asioNotifyEvent = devCtx->Shm.NotifyEvent;
        }

        /*
         * Publish updated WASAPI PosSnap once per completion (includes both newly
         * completed PlayRingCursorFrames and newly submitted SubmitRingCursorFrames).
         * TA-T1-4: RUNNING steady state uses 5-field dynamic seqlock (0 DevCtx->Ks
         * loads inside odd window); non-RUNNING transitions fall back to full 15-field.
         */
        if (owner == NUDDC_OWNER_WASAPI && !submitPostroll && !wasPostroll) {
            if (streamState == NUDDC_STATE_RUNNING) {
                NuddcKsPublishPosSnapDynamicLocked(devCtx);
            } else {
                NuddcKsPublishPosSnapLocked(devCtx, FALSE);
            }
        }

        if (!telemFull) {
            /* Silent mode: capture 1st DPC CPU core once per session (0 ns steady-state) + DpcCount */
            if (eng->HasLastDpcCpu == 0U && atDpc && !isStopCancel) {
                NuddcCaptureFirstDpcCoreLockedCold(eng);
            }
            eng->DpcCount++;
        }
    }

    NuddcReleaseEngineLock(&hot->LockLine.SpinLock, atDpc, oldIrql);

    /*
     * Dispatch ALL prepared OUT URBs BEFORE KeSetEvent so cross-core IPIs
     * never add latency to the USB xHCI Isoch submission path. Cold failure recovery
     * is outlined into NuddcRecoverOutDispatchFailCold.
     */
    for (i = 0U; i < planCount; ++i) {
        NUDDC_OUT_SUBMIT_PLAN* pCur    = (i == 0U) ? &plan0 : &plan1;
        uint32_t               dispRes = NuddcDispatchPreparedOutSlot(pCur, syncDepth);
        if ((dispRes & NUDDC_DISPATCH_SENT) == 0U) {
            uint32_t recRes = NuddcRecoverOutDispatchFailCold(
                devCtx,
                pCur,
                ((dispRes & NUDDC_DISPATCH_CHAINED_INVALID) != 0U) ? TRUE : FALSE,
                qpcStart,
                &asioNotifyEvent
            );
            if ((recRes & NUDDC_RECOVER_RELEASE_REF) != 0U) {
                refsToRelease++;
            }
            if ((recRes & NUDDC_RECOVER_WAKE_WAVERT) != 0U) {
                wakeWaveRtAfterFail = TRUE;
            }
        }
    }

    /* Wake active audio client AFTER USB URBs are submitted */
    if (asioNotifyEvent != NULL) {
        KeSetEvent(asioNotifyEvent, IO_NO_INCREMENT, FALSE);
    }
    if (waveRtPack.Count > 0U) {
        NuddcSignalWaveRtEventPack(&waveRtPack);
    }
    if (wakeWaveRtAfterFail && waveRtPack.Count == 0U) {
        NuddcKsSignalAllNotifyEvents(devCtx);
    }

    /* Full telemetry mode outlined into cold helper (disabled by default during listening) */
    if (telemFull) {
        NuddcRecordOutTelemFullCold(devCtx, qpcStart);
    }

    /* Batch release retired slot ref(s) + execution pin in 1 LOCK XADD */
    NuddcReleaseActiveUrbRefs(hot, refsToRelease);
}
#pragma code_seg()

/* =========================================================================
 * Post-Hot-Block Outlined Cold DPC Recovery & Telemetry Helpers
 * (Strictly non-paged .text; never placed in PAGE section)
 * ========================================================================= */

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) BOOLEAN
NuddcRetryChainedOutFallback(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _Inout_ NUDDC_OUT_SUBMIT_PLAN* Plan
)
{
    PNUDDC_HOT_RUNTIME   hot  = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng  = &hot->Engine;
    PNUDDC_OUT_URB_SLOT  slot = Plan->Slot;
    LONG                 owner;
    const uint8_t*       ringBase = NULL;
    uint32_t             ringCapBytes = 0U;
    KIRQL                oldIrql;

    if (Plan->UseChainedMdl == 0U || slot == NULL || slot->DmaBuf == NULL) {
        return FALSE;
    }

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    owner = ReadAcquire(&DevCtx->ActiveStreamOwner);
    if (owner == NUDDC_OWNER_ASIO) {
        if (DevCtx->Shm.ShmKernelVa != NULL) {
            ringBase     = NUDDC_SHM_RING_BYTES(DevCtx->Shm.ShmKernelVa);
            ringCapBytes = eng->ActiveRingCapFrames * NUDDC_FRAME_STRIDE_BYTES;
        }
    } else if (owner == NUDDC_OWNER_WASAPI) {
        if (DevCtx->Ks.BufferAttached != 0U && DevCtx->Ks.WaveRtKernelVa != NULL) {
            ringBase     = (const uint8_t*)DevCtx->Ks.WaveRtKernelVa;
            ringCapBytes = DevCtx->Ks.BufferFrames * NUDDC_FRAME_STRIDE_BYTES;
        }
    }

    if (ringBase == NULL ||
        ((uint64_t)Plan->ZeroCopyByteOffset + (uint64_t)Plan->FirstBytes) > (uint64_t)ringCapBytes ||
        Plan->SecondBytes > ringCapBytes ||
        ((uint64_t)Plan->FirstBytes + (uint64_t)Plan->SecondBytes) > (uint64_t)(((uint32_t)slot->DmaBufPages) << 9)) {
        KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
        return FALSE;
    }

    NuddcCopyMemScalar(slot->DmaBuf, ringBase + Plan->ZeroCopyByteOffset, Plan->FirstBytes);
    NuddcCopyMemScalar(((uint8_t*)slot->DmaBuf) + Plan->FirstBytes, ringBase, Plan->SecondBytes);

    eng->ChainedMdlFallbackLatched = 1U;
    slot->UsedZeroCopy             = 0U;
    slot->UsedChainedMdl           = 0U;
    if (owner == NUDDC_OWNER_ASIO) {
        hot->ZcLine.ZcStartFrames[slot->SlotIndex] = ~0ULL;
    }
    if (eng->ZeroCopyUrbCount > 0ULL) {
        eng->ZeroCopyUrbCount--;
    }
    eng->CopyFallbackUrbCount++;
    NuddcPublishAsioSafeReadAndTimingSeqLockedCold(
        hot,
        (owner == NUDDC_OWNER_ASIO) ? (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa : NULL,
        NUDDC_PUB_FLAG_SAFE_READ,
        0ULL
    );
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);

    Plan->UseZeroCopy   = 0U;
    Plan->UseChainedMdl = 0U;
    Plan->ShmDmaMdl     = NULL;
    {
        PURB urb = slot->ActiveUrbPtr;
        if (urb != NULL) {
            uint32_t pktIdx;
            for (pktIdx = 0U; pktIdx < Plan->NumPackets; ++pktIdx) {
                urb->UrbIsochronousTransfer.IsoPacket[pktIdx].Length = 0UL;
                urb->UrbIsochronousTransfer.IsoPacket[pktIdx].Status = 0;
            }
        }
    }
    return ((NuddcDispatchPreparedOutSlot(Plan, 0U) & NUDDC_DISPATCH_SENT) != 0U) ? TRUE : FALSE;
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) uint32_t
NuddcRecoverOutDispatchFailCold(
    _In_    PNUDDC_DEVICE_CONTEXT DevCtx,
    _Inout_ NUDDC_OUT_SUBMIT_PLAN* Plan,
    _In_    BOOLEAN ChainedInvalid,
    _In_    LARGE_INTEGER QpcStart,
    _Inout_ PKEVENT* InOutAsioNotifyEvent
)
{
    PNUDDC_HOT_RUNTIME   hot        = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng        = &hot->Engine;
    PNUDDC_OUT_URB_SLOT  failedSlot = Plan->Slot;
    LONG                 curOwner;
    LONG                 curState;
    NUDDC_SHM_HEADER*    curHdr;
    uint32_t             resFlags   = NUDDC_RECOVER_RELEASE_REF;
    KIRQL                oldIrql;

    if (ChainedInvalid && Plan->UseChainedMdl != 0U &&
        NuddcRetryChainedOutFallback(DevCtx, Plan)) {
        return 0U;
    }

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    curOwner = ReadAcquire(&DevCtx->ActiveStreamOwner);
    curState = ReadAcquire(&DevCtx->StreamState);
    curHdr   = (curOwner == NUDDC_OWNER_ASIO)
             ? (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa
             : NULL;

    NuddcResetOutSlotLocked(hot, failedSlot);
    if (ChainedInvalid) {
        eng->ChainedMdlFallbackLatched = 1U;
    }

    if (Plan->IsPostroll != 0U) {
        /* Abort remaining post-roll cleanly without touching stream cursors or waking clients */
        eng->DrainingPostroll      = 0U;
        eng->PostrollUrbsRemaining = 0U;
        eng->PostrollUrbMs         = 0U;
        KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
        return resFlags;
    }

    NuddcPublishAsioSafeReadAndTimingSeqLockedCold(hot, curHdr, NUDDC_PUB_FLAG_SAFE_READ, 0ULL);

    /*
     * Preserve WASAPI CompletedFrames / PlayRingCursorFrames / CompletedPackets invariant
     * ONLY while the stream remains RUNNING with other OUT URBs still in flight; never
     * advance completed frames on STOPPING purge cancellations or fatal last-slot failure.
     */
    if (curOwner == NUDDC_OWNER_WASAPI &&
        curState == NUDDC_STATE_RUNNING &&
        eng->ActiveOutCount > 0U &&
        Plan->IsPreroll == 0U &&
        Plan->TotalFrames > 0U) {
        if (NuddcAdvanceWasapiCompletedLocked(
                &DevCtx->Ks,
                Plan->TotalFrames,
                (uint64_t)QpcStart.QuadPart)) {
            resFlags |= NUDDC_RECOVER_WAKE_WAVERT;
        }
    }

    /* Never leave StreamState == RUNNING with 0 active OUT URBs */
    if (eng->ActiveOutCount == 0U && curState == NUDDC_STATE_RUNNING) {
        NuddcEnterAsyncErrorLockedCold(DevCtx, curOwner, curHdr, NULL);
        curState = NUDDC_STATE_ERROR;
        if (curOwner == NUDDC_OWNER_ASIO && *InOutAsioNotifyEvent == NULL &&
            DevCtx->Shm.NotifyEvent != NULL) {
            /* Safe without ObRef: caller NuddcOutUrbCompletion holds +1 execution pin past KeSetEvent. */
            *InOutAsioNotifyEvent = DevCtx->Shm.NotifyEvent;
        } else if (curOwner == NUDDC_OWNER_WASAPI) {
            resFlags |= NUDDC_RECOVER_WAKE_WAVERT;
        }
    }

    if (curOwner == NUDDC_OWNER_WASAPI) {
        NuddcKsPublishPosSnapLocked(
            DevCtx,
            (curState == NUDDC_STATE_RUNNING) ? TRUE : FALSE
        );
    }

    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
    return resFlags;
}

static __declspec(noinline) void
NuddcCaptureFirstDpcCoreLockedCold(
    _In_ PNUDDC_STREAM_ENGINE Eng
)
{
    ULONG curCpu = KeGetCurrentProcessorNumberEx(NULL);
    Eng->LastDpcCpuCore = curCpu;
    Eng->HasLastDpcCpu  = 1U;
}

#define NUDDC_LEASE_MODE_RELEASE 0U
#define NUDDC_LEASE_MODE_ACQUIRE 1U
#define NUDDC_LEASE_MODE_CLEANUP 2U

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) NTSTATUS
NuddcStreamUpdateFileLeaseLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDFFILEOBJECT FileObject,
    _In_ uint8_t Mode
)
{
    PNUDDC_HOT_RUNTIME   hot;
    PNUDDC_STREAM_ENGINE eng;
    PNUDDC_FILE_CONTEXT  fctx;
    NTSTATUS             status = STATUS_SUCCESS;
    KIRQL                oldIrql;

    if (DevCtx == NULL || DevCtx->Hot == NULL || FileObject == NULL) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    hot  = DevCtx->Hot;
    eng  = &hot->Engine;
    fctx = NuddcGetFileContext(FileObject);
    if (fctx == NULL) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (Mode == NUDDC_LEASE_MODE_ACQUIRE) {
        if (fctx->CleanedUp != FALSE) {
            status = STATUS_FILE_CLOSED;
        } else if (!fctx->HoldsTelemetryLease) {
            fctx->HoldsTelemetryLease = TRUE;
            eng->TelemetryLeaseCount++;
        }
    } else {
        if (Mode == NUDDC_LEASE_MODE_CLEANUP) {
            fctx->CleanedUp = TRUE;
        }
        if (fctx->HoldsTelemetryLease) {
            fctx->HoldsTelemetryLease = FALSE;
            if (eng->TelemetryLeaseCount > 0U) {
                eng->TelemetryLeaseCount--;
            }
        }
    }
    NuddcRefreshEngineDerivedFlagsLocked(eng);
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
    return status;
}

_Use_decl_annotations_
__declspec(noinline) void
NuddcStreamCleanupFileLocked(
    PNUDDC_DEVICE_CONTEXT DevCtx,
    WDFFILEOBJECT FileObject
)
{
    (void)NuddcStreamUpdateFileLeaseLocked(DevCtx, FileObject, NUDDC_LEASE_MODE_CLEANUP);
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcRecordOutTelemFullCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ LARGE_INTEGER QpcStart
)
{
    PNUDDC_HOT_RUNTIME   hot    = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng    = &hot->Engine;
    LARGE_INTEGER        qpcEnd = KeQueryPerformanceCounter(NULL);
    ULONG                curCpu = KeGetCurrentProcessorNumberEx(NULL);
    uint64_t             delta  = (qpcEnd.QuadPart > QpcStart.QuadPart)
                                ? (uint64_t)(qpcEnd.QuadPart - QpcStart.QuadPart)
                                : 0ULL;
    uint64_t             us_x100;
    uint32_t             dpcUs;
    KIRQL                oldIrql;

    if (delta > 100000000ULL) {
        delta = 100000000ULL;
    }
    us_x100 = (delta * 100000000ULL) / eng->QpcFreqHz;
    dpcUs   = (uint32_t)(us_x100 / 100ULL);

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    eng->DpcCount++;
    eng->DpcIntervalCount++;
    eng->DpcIntervalSumUs_x100 += us_x100;
    eng->DpcLastUs = dpcUs;
    if (dpcUs > eng->DpcMaxUs) {
        eng->DpcMaxUs = dpcUs;
    }
    if (eng->HasLastDpcCpu != 0U && curCpu != eng->LastDpcCpuCore) {
        eng->CoreMigrationCount++;
    }
    eng->LastDpcCpuCore = curCpu;
    eng->HasLastDpcCpu  = 1U;
    {
        NUDDC_SHM_HEADER* liveHdr = NuddcGetActiveAsioHdrLocked(DevCtx);
        if (liveHdr != NULL) {
            WriteNoFence((volatile LONG*)&liveHdr->LiveTelem.DpcLastUs, (LONG)dpcUs);
            WriteNoFence((volatile LONG*)&liveHdr->LiveTelem.DpcMaxUs, (LONG)eng->DpcMaxUs);
        }
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

/* =========================================================================
 * Non-Paged SpinLock Helpers for PAGE-resident Start / StopAndDrain
 * (Guarantees 0 KeAcquireSpinLock calls inside PAGE code)
 * ========================================================================= */

/* Shared locked CAS-metadata filler (used by LiveTuningSnapshotLocked & LiveTuningCommitLocked) */
static __declspec(noinline) void
NuddcFillLiveTuningCasLocked(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _Out_ NUDDC_LIVE_TUNING_CAS_META* Cas
)
{
    PNUDDC_STREAM_ENGINE eng      = &DevCtx->Hot->Engine;
    LONG                 curOwner = ReadAcquire(&DevCtx->ActiveStreamOwner);

    NuddcZeroMemScalar(Cas, sizeof(*Cas));
    Cas->RateHz              = NuddcResolveIdleTuningRateHz(
        (int)curOwner,
        eng->SampleRateHz,
        DevCtx->Shm.FormatConfigured ? 1 : 0,
        DevCtx->Shm.ConfiguredRateHz
    );
    Cas->IsWasapiWithBuf     = (curOwner == NUDDC_OWNER_WASAPI &&
                                DevCtx->Ks.BufferAttached != 0U &&
                                DevCtx->Ks.BufferFrames > 0U) ? 1U : 0U;
    Cas->KsPacketMode        = (DevCtx->Ks.BufferAttached != 0U)
                             ? NuddcKsIsPacketModeLocked(DevCtx)
                             : 0U;
    Cas->KsFrameStrideBytes  = (DevCtx->Ks.BufferAttached != 0U &&
                                DevCtx->Ks.FrameStrideBytes != 0U)
                             ? DevCtx->Ks.FrameStrideBytes
                             : (uint8_t)NUDDC_FRAME_STRIDE_BYTES;
    Cas->KsBufferFrames      = DevCtx->Ks.BufferFrames;
    Cas->KsNotificationCount = DevCtx->Ks.NotificationCount;
    Cas->StreamState         = ReadAcquire(&DevCtx->StreamState);
    Cas->RequestedPrerollMs  = eng->RequestedPrerollMs;
    Cas->PoolAllocated       = eng->PoolAllocated;
    Cas->PoolMaxUrbMs        = eng->PoolMaxUrbMs;
    Cas->PoolOutSlots        = eng->PoolOutSlots;
    Cas->PoolMaxFbUrbMs      = eng->PoolMaxFbUrbMs;
}

/* Shared snapshot & format commit helpers (used by stream_engine, ks_bus, ioctl) */
_Use_decl_annotations_
__declspec(noinline) void
NuddcStreamLiveTuningSnapshotLocked(
    PNUDDC_DEVICE_CONTEXT DevCtx,
    NUDDC_LIVE_TUNING_SNAPSHOT* Snap
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    NuddcCopyMemScalar(&Snap->ActiveTuning, &eng->ActiveTuning, sizeof(eng->ActiveTuning));
    NuddcFillLiveTuningCasLocked(DevCtx, &Snap->Cas);
    Snap->AsioShmRateHz             = (DevCtx->Shm.FormatConfigured && DevCtx->Shm.ConfiguredRateHz != 0U)
                                    ? DevCtx->Shm.ConfiguredRateHz
                                    : 44100U;
    Snap->ChainedMdlFallbackLatched = eng->ChainedMdlFallbackLatched;
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

/* Shared CAS check + ActiveTuning copy + telemetry refresh under SpinLock */
static __declspec(noinline) BOOLEAN
NuddcTryCommitTuningLocked(
    _Inout_ PNUDDC_STREAM_ENGINE Eng,
    _In_    uint32_t ExpectedGen,
    _In_    const NUDDC_TUNING_PARAMS* NewTuning
)
{
    if (Eng->ActiveTuning.TuningGeneration != ExpectedGen) {
        return FALSE;
    }
    NuddcCopyMemScalar(&Eng->ActiveTuning, NewTuning, sizeof(*NewTuning));
    NuddcRefreshEngineDerivedFlagsLocked(Eng);
    return TRUE;
}

_Use_decl_annotations_
__declspec(noinline) BOOLEAN
NuddcStreamCommitFormatLocked(
    PNUDDC_DEVICE_CONTEXT DevCtx,
    BOOLEAN IsAsio,
    uint32_t ExpectedTuningGen,
    uint32_t SampleRateHz,
    int8_t RateSlot,
    uint32_t FormatTag,
    uint32_t BufferFrames,
    uint32_t SilenceWord,
    const NUDDC_ALT_CAP* AltCap,
    const NUDDC_TUNING_PARAMS* ClampedTuning,
    uint16_t NewRequestedPrerollMs,
    uint32_t RingCap
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (!NuddcTryCommitTuningLocked(eng, ExpectedTuningGen, ClampedTuning)) {
        KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
        return FALSE;
    }

    eng->SampleRateHz       = SampleRateHz;
    eng->FormatTag          = FormatTag;
    eng->SilenceWord        = SilenceWord;
    eng->ActiveRateSlot     = RateSlot;
    NuddcCopyMemScalar(&eng->ActiveAltCap, AltCap, sizeof(*AltCap));
    eng->RequestedPrerollMs = NewRequestedPrerollMs;
    eng->ShmUrbMetaDirty    = 1U;

    if (IsAsio) {
        eng->AsioBufferFrames        = BufferFrames;
        eng->ActiveRingCapFrames     = RingCap;
        eng->ActiveRingMask          = RingCap - 1U;
        DevCtx->Shm.FormatConfigured = TRUE;
        DevCtx->Shm.ConfiguredRateHz = SampleRateHz;
        NuddcPublishTuningToShmLocked(DevCtx, FALSE);
    }

    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
    return TRUE;
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) BOOLEAN
NuddcStreamStartInitStateLocked(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_  LONG Owner,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_  const NUDDC_TUNING_PARAMS* ClampedTuning,
    _In_  const NUDDC_PACING_STATE* InitPacing,
    _In_  int8_t RateSlot,
    _In_  uint8_t PpmCacheHit,
    _In_  uint32_t PrecomputedPrerollFrames,
    _In_  uint32_t PrecomputedAsioRingCap,
    _Out_ uint32_t* OutTargetQueue
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    *OutTargetQueue = 0U;
    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (!NuddcTryCommitTuningLocked(eng, ClampedTuning->TuningGeneration, ClampedTuning)) {
        KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
        return FALSE;
    }
    NuddcCopyMemScalar(&eng->Pacing, InitPacing, sizeof(*InitPacing));
    eng->ActiveRateSlot         = RateSlot;
    eng->PpmCacheHit            = PpmCacheHit;
    eng->PrerollFramesRemaining = PrecomputedPrerollFrames;

    /*
     * For WASAPI PAUSE->RUN, resume seamlessly at CompletedFrames (0 on fresh STOP->RUN)
     * and explicitly clear stale LastCompletedQpcTicks (synced to PosSnap via seqlock) so
     * GetOutputStreamPresentationPosition pairs CompletedFrames with fresh QPC until the
     * first post-resume URB completes. PlayRingCursorFrames & PacketFrameAccum are already
     * maintained incrementally with 0 DIV across all completions and resets.
     */
    if (Owner == NUDDC_OWNER_WASAPI) {
        PNUDDC_KS_STATE ks = &DevCtx->Ks;
        ks->StreamFaulted          = 0U;
        eng->SubmittedFrameIndex   = ks->CompletedFrames;
        ks->LastCompletedQpcTicks  = 0ULL;
        ks->SubmitRingCursorFrames = ks->PlayRingCursorFrames;
        NT_ASSERT(ks->BufferFrames == 0U ||
                  ks->PlayRingCursorFrames == (uint32_t)(ks->CompletedFrames % (uint64_t)ks->BufferFrames));
        NT_ASSERT(ks->NotificationCount == 0U || ks->PacketFrames == 0U ||
                  ks->PacketFrameAccum == (uint32_t)(ks->CompletedFrames % (uint64_t)ks->PacketFrames));
        NuddcKsPublishPosSnapLocked(DevCtx, FALSE);
    } else {
        eng->ActiveRingCapFrames = PrecomputedAsioRingCap;
        eng->ActiveRingMask      = PrecomputedAsioRingCap - 1U;
        eng->SubmittedFrameIndex = 0ULL;
    }

    {
        volatile uint64_t* zc = hot->ZcLine.ZcStartFrames;
        uint32_t           i;
        for (i = 0U; i < NUDDC_OUT_URB_SLOTS; ++i) {
            zc[i] = ~0ULL;
        }
    }

    eng->SafeReadFrameIndex      = eng->SubmittedFrameIndex;
    eng->LastNotifiedWriteIdx    = ~0ULL;
    eng->LastOutEndedWithSilence = 1U;
    eng->ShmUrbMetaDirty         = 1U;

    /* Zero contiguous hot (124B) & cold per-session reset blocks in 2 scalar calls (0 XMM, 0 CRT memset) */
    NuddcZeroMemScalar(
        &eng->TotalFramesSent,
        FIELD_OFFSET(NUDDC_STREAM_ENGINE, PrerollFramesRemaining) - FIELD_OFFSET(NUDDC_STREAM_ENGINE, TotalFramesSent)
    );
    NuddcZeroMemScalar(
        &eng->DpcIntervalCount,
        sizeof(NUDDC_STREAM_ENGINE) - FIELD_OFFSET(NUDDC_STREAM_ENGINE, DpcIntervalCount)
    );
    eng->PostrollUrbMs = 0U;

    /* TA-T2-3: EffectiveOutPoolIdx (+423) lies inside the per-session reset block; sync strictly AFTER zeroing */
    NuddcRefreshEngineDerivedFlagsLocked(eng);

    if (Hdr != NULL) {
        NuddcPublishTuningToShmLocked(DevCtx, FALSE);
    }
    *OutTargetQueue = eng->ActiveTuning.EffectiveQueueCount;
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
    return TRUE;
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcStreamStartSeedFramesLocked(
    _In_     PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_     BOOLEAN HasCurFrame,
    _In_     ULONG CurFrame
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    /*
     * TA-T1-1 Trap 1B + TA-T2-3: Publish StreamState == RUNNING strictly inside
     * SpinLock so any concurrent SET_TUNING_LIVE that snapshotted an idle state
     * fails CAS, then immediately clamp ActiveTuning to active pool ceilings and
     * sync derived flags BEFORE seeding initial OUT/FB frames and launching FB URBs.
     */
    WriteRelease(&DevCtx->StreamState, NUDDC_STATE_RUNNING);
    if (Hdr != NULL) {
        WriteRelease((volatile LONG*)&Hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);
    }
    if (NuddcClampTuningToPoolCeiling(
            &eng->ActiveTuning,
            eng->PoolAllocated,
            eng->PoolMaxUrbMs,
            eng->PoolOutSlots,
            eng->PoolMaxFbUrbMs) != 0) {
        eng->ShmUrbMetaDirty = 1U;
    }
    NuddcRefreshEngineDerivedFlagsLocked(eng);

    if (HasCurFrame) {
        uint32_t baseFrame   = CurFrame + eng->ActiveTuning.StartMarginFrames;
        uint32_t initUrbMs   = eng->ActiveTuning.EffectiveUrbMs;
        BOOLEAN  isExplicit  = (eng->ActiveTuning.StartMode == NUDDC_START_EXPLICIT_FRAME) ? TRUE : FALSE;
        BOOLEAN  isFbAligned = (isExplicit && eng->ActiveTuning.FbPhaseAlign != 0U) ? TRUE : FALSE;
        BOOLEAN  initSparse  = (isFbAligned &&
                                (eng->ActiveTuning.ExtFlags & NUDDC_EXT_REQ_FB_SPARSE_1PKT) != 0U &&
                                eng->FbSparseFallbackLatched == 0U) ? TRUE : FALSE;

        if (initUrbMs == 0U) {
            initUrbMs = 1U;
        }
        eng->NextOutStartFrame   = baseFrame;
        eng->ExplicitFrameSeeded = 1U;
        eng->OutFrameEverSeeded  = isExplicit ? 1U : 0U;
        /*
         * Sparse 1-pkt FB IN (bInterval=4, ESIT at uFrame 0) aligns to
         * (baseFrame + initUrbMs, uFrame 0) -- ~50-125 us AFTER OUT URB #0 ends at
         * (baseFrame + initUrbMs - 1, uFrame 7) for clean MSI coalescing;
         * contiguous FB aligns to baseFrame.
         */
        eng->NextFbStartFrame    = initSparse ? (baseFrame + initUrbMs) : baseFrame;
        eng->FbFrameSeeded       = isFbAligned ? 1U : 0U;
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

/* Unified START FB slot prepare (OutPlan!=NULL) & rollback (OutPlan==NULL) under SpinLock */
_IRQL_requires_max_(DISPATCH_LEVEL)
_Success_(return != FALSE)
static __declspec(noinline) BOOLEAN
NuddcStreamStartFbSlotLocked(
    _In_      PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_      uint32_t SlotIndex,
    _Out_opt_ NUDDC_FB_SUBMIT_PLAN* OutPlan
)
{
    PNUDDC_HOT_RUNTIME hot        = DevCtx->Hot;
    PNUDDC_FB_URB_SLOT slot       = &hot->FbSlots[SlotIndex];
    BOOLEAN            fbPrepared = FALSE;
    KIRQL              oldIrql;

    if (OutPlan != NULL) {
        OutPlan->Valid = 0U;
    }
    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    slot->UsedExplicitFrame  = 0U;
    slot->UsedSparse1Pkt     = 0U;
    slot->ReplenishFailCount = 0U;
    if (OutPlan != NULL) {
        slot->InUse = 1U;
        fbPrepared  = NuddcPrepareFbSlotLocked(DevCtx, slot, FALSE, OutPlan);
        if (!fbPrepared) {
            slot->InUse             = 0U;
            slot->UsedExplicitFrame = 0U;
            slot->UsedSparse1Pkt    = 0U;
        }
    } else {
        slot->InUse = 0U;
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
    return fbPrepared;
}

_IRQL_requires_max_(DISPATCH_LEVEL)
_Success_(return != FALSE)
static __declspec(noinline) BOOLEAN
NuddcStreamStartPrepOutBatchLocked(
    _In_    PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_    LONG Owner,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _Out_writes_to_(NUDDC_OUT_URB_SLOTS, *OutPlanCount) NUDDC_OUT_SUBMIT_PLAN* Plans,
    _Out_   uint32_t* OutPlanCount,
    _Out_   uint32_t* OutRefsToRelease,
    _Out_   PBOOLEAN OutShouldSignal,
    _Out_   uint32_t* OutTargetQueue
)
{
    PNUDDC_HOT_RUNTIME   hot           = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng           = &hot->Engine;
    uint32_t             planCount     = 0U;
    uint32_t             refsToRelease = 0U;
    BOOLEAN              shouldSignal  = FALSE;
    BOOLEAN              prepFailed    = FALSE;
    uint32_t             targetQueue;
    uint32_t             i;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    targetQueue = eng->ActiveTuning.EffectiveQueueCount;
    if (targetQueue > (uint32_t)eng->PoolOutSlots) {
        targetQueue = (uint32_t)eng->PoolOutSlots;
    }
    if (targetQueue > NUDDC_OUT_URB_SLOTS) {
        targetQueue = NUDDC_OUT_URB_SLOTS;
    }

    if (ReadAcquire(&DevCtx->StreamState) != NUDDC_STATE_RUNNING || targetQueue == 0U) {
        prepFailed = TRUE;
    } else {
        for (i = 0U; i < targetQueue; ++i) {
            hot->OutSlots[i].InUse = 1U;
            eng->ActiveOutCount++;
            if (NuddcPrepareOutSlotLocked(
                    Owner,
                    Hdr,
                    &hot->OutSlots[i],
                    0U,
                    0UL,
                    0LL,
                    &Plans[planCount],
                    &shouldSignal)) {
                InterlockedIncrement(&hot->DrainLine.TotalActiveUrbCount);
                planCount++;
            } else {
                NuddcResetOutSlotLocked(hot, &hot->OutSlots[i]);
                prepFailed = TRUE;
                break;
            }
        }
    }

    if (prepFailed) {
        uint32_t k;
        for (k = 0U; k < planCount; ++k) {
            NuddcResetOutSlotLocked(hot, Plans[k].Slot);
        }
        refsToRelease = planCount;
        planCount     = 0U;
        NuddcPublishAsioSafeReadAndTimingSeqLockedCold(hot, Hdr, NUDDC_PUB_FLAG_SAFE_READ, 0ULL);
    } else if (Owner == NUDDC_OWNER_WASAPI) {
        /* Publish PosSnap with IsRunning=1 and initial SubmitRingCursorFrames */
        NuddcKsPublishPosSnapLocked(DevCtx, TRUE);
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);

    *OutPlanCount     = planCount;
    *OutRefsToRelease = refsToRelease;
    *OutShouldSignal  = shouldSignal;
    *OutTargetQueue   = targetQueue;
    return (!prepFailed) ? TRUE : FALSE;
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcStreamStartRollbackOutBatchLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_reads_(PlanCount) const NUDDC_OUT_SUBMIT_PLAN* Plans,
    _In_ uint32_t StartIndex,
    _In_ uint32_t PlanCount,
    _In_ BOOLEAN ChainedInvalid
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    uint32_t             k;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (ChainedInvalid) {
        eng->ChainedMdlFallbackLatched = 1U;
    }
    for (k = StartIndex; k < PlanCount; ++k) {
        NuddcResetOutSlotLocked(hot, Plans[k].Slot);
    }
    NuddcPublishAsioSafeReadAndTimingSeqLockedCold(hot, Hdr, NUDDC_PUB_FLAG_SAFE_READ, 0ULL);
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) BOOLEAN
NuddcStreamStopBeginLocked(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_  LONG PrevOwner,
    _In_  BOOLEAN AllowGraceful,
    _In_  BOOLEAN ForSuspend,
    _In_  uint32_t PrecomputedFadeFrames,
    _In_  uint32_t PrecomputedFadeStepQ30,
    _Out_ uint32_t* OutPostrollDrainMs,
    _Out_ PLONG PrevStateOut
)
{
    PNUDDC_HOT_RUNTIME   hot         = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng         = &hot->Engine;
    NUDDC_SHM_HEADER*    hdr;
    LONG                 prevState;
    BOOLEAN              doGraceful;
    uint32_t             drainMsOut  = 0U;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    hdr       = (PrevOwner == NUDDC_OWNER_ASIO) ? (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa : NULL;
    prevState = ReadAcquire(&DevCtx->StreamState);

    /*
     * Graceful click-free stop post-roll (16 ms fade+silence) runs ONLY on clean
     * user STOP / WASAPI STOP/PAUSE while hardware is attached and OUT URBs are in flight.
     */
    doGraceful = (AllowGraceful &&
                  prevState == NUDDC_STATE_RUNNING &&
                  eng->RunningBiasActive != 0U &&
                  eng->ActiveOutCount > 0U &&
                  ReadAcquire(&DevCtx->HardwarePresent) != 0 &&
                  ReadAcquire(&DevCtx->DeviceInD0) != 0 &&
                  DevCtx->OutIsochPipe != NULL) ? TRUE : FALSE;

    eng->PostrollFadeStepQ30         = 0U;
    eng->PostrollFadeUQ30            = 0U;
    eng->PostrollFadeRemainingFrames = 0U;
    eng->PostrollUrbMs               = 0U;

    if (doGraceful) {
        uint32_t effUrbMs     = eng->ActiveTuning.EffectiveUrbMs;
        uint32_t postrollUrbs;
        int32_t  lastPair[2];

        lastPair[0] = 0;
        lastPair[1] = 0;

        if (effUrbMs == 0U) {
            effUrbMs = 1U;
        }
        if (eng->PoolMaxUrbMs > 0U && effUrbMs > (uint32_t)eng->PoolMaxUrbMs) {
            effUrbMs = (uint32_t)eng->PoolMaxUrbMs;
        }
        /* effUrbMs is strictly power-of-two in {1,2,4,8,16} -> 16 >> poolIdx gives {16,8,4,2,1} with 0 DIVs */
        postrollUrbs       = 16U >> NuddcUrbMsToPoolIndex(effUrbMs);
        eng->PostrollUrbMs = (uint8_t)effUrbMs;
        {
            uint32_t inFlightMs = 0U;
            uint32_t slotIdx;
            for (slotIdx = 0U; slotIdx < NUDDC_OUT_URB_SLOTS; ++slotIdx) {
                if (hot->OutSlots[slotIdx].InUse != 0U) {
                    uint32_t slotMs = hot->OutSlots[slotIdx].UrbMsInFlight;
                    inFlightMs += (slotMs > 0U) ? slotMs : effUrbMs;
                }
            }
            drainMsOut = inFlightMs + (postrollUrbs * effUrbMs);
        }

        /* Read last transmitted PCM frame ONCE at stop (PrecomputedFadeFrames==0 for DSD) */
        if (PrecomputedFadeFrames > 0U &&
            eng->LastOutEndedWithSilence == 0U &&
            eng->PrerollFramesRemaining == 0U &&
            eng->SubmittedFrameIndex > 0ULL) {
            const uint8_t* ringBase = NULL;
            uint32_t       ringCap  = 0U;
            uint32_t       ringPos  = 0U;
            uint8_t        stride   = NUDDC_FRAME_STRIDE_BYTES;

            if (PrevOwner == NUDDC_OWNER_ASIO && hdr != NULL) {
                uint32_t prodFlags = (uint32_t)ReadAcquire((volatile LONG*)&hdr->Producer.ProducerFlags);
                if ((prodFlags & NUDDC_PROD_FLAG_MUTE_REQUEST) == 0U) {
                    ringBase = NUDDC_SHM_RING_BYTES(hdr);
                    ringCap  = eng->ActiveRingCapFrames;
                    ringPos  = (uint32_t)((eng->SubmittedFrameIndex - 1ULL) & (uint64_t)eng->ActiveRingMask);
                }
            } else if (PrevOwner == NUDDC_OWNER_WASAPI &&
                       DevCtx->Ks.BufferAttached != 0U &&
                       DevCtx->Ks.WaveRtKernelVa != NULL &&
                       DevCtx->Ks.BufferFrames > 0U) {
                ringBase = (const uint8_t*)DevCtx->Ks.WaveRtKernelVa;
                ringCap  = DevCtx->Ks.BufferFrames;
                ringPos  = (DevCtx->Ks.SubmitRingCursorFrames > 0U)
                         ? (DevCtx->Ks.SubmitRingCursorFrames - 1U)
                         : (DevCtx->Ks.BufferFrames - 1U);
                stride   = DevCtx->Ks.FrameStrideBytes;
            }
            if (ringBase != NULL && ringCap > 0U) {
                NuddcCopyRingFramesToDmaCold(lastPair, ringBase, ringCap, ringPos, 1U, stride);
            }
        }

        eng->PostrollLastL = lastPair[0];
        eng->PostrollLastR = lastPair[1];
        if (lastPair[0] != 0 || lastPair[1] != 0) {
            eng->PostrollFadeStepQ30         = PrecomputedFadeStepQ30;
            eng->PostrollFadeRemainingFrames = PrecomputedFadeFrames;
        }

        eng->PostrollUrbsRemaining = (uint8_t)postrollUrbs;
        eng->DrainingPostroll      = 1U;
    } else {
        eng->DrainingPostroll      = 0U;
        eng->PostrollUrbsRemaining = 0U;
    }

    if (prevState == NUDDC_STATE_RUNNING || prevState == NUDDC_STATE_STOPPING || eng->RunningBiasActive != 0U) {
        /*
         * Keep DevCtx->StreamState == STOPPING internally so hot DPC cancel guards stay
         * uniform. On S3 suspend (ForSuspend), publish SUSPENDED to ASIO SHM
         * so mmcss_thread parks quietly instead of firing kAsioResetRequest during D0Exit.
         */
        WriteRelease(&DevCtx->StreamState, NUDDC_STATE_STOPPING);
        if (hdr != NULL) {
            WriteRelease((volatile LONG*)&hdr->Consumer.StreamState,
                ForSuspend ? NUDDC_STATE_SUSPENDED : NUDDC_STATE_STOPPING);
        }
    }
    NuddcPacingClearCrystalLock(&eng->Pacing);
    eng->FbSparseActive            = 0U;
    eng->PrerollFramesRemaining    = 0U;
    if (PrevOwner == NUDDC_OWNER_WASAPI) {
        NuddcKsPublishPosSnapLocked(DevCtx, FALSE);
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);

    *OutPostrollDrainMs = drainMsOut;
    *PrevStateOut       = prevState;
    return doGraceful;
}

#define NUDDC_STOP_ACTION_CLEAR_POSTROLL 0U
#define NUDDC_STOP_ACTION_RESTORE_WASAPI 1U

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcStreamStopActionLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint8_t Action
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (Action == NUDDC_STOP_ACTION_CLEAR_POSTROLL) {
        eng->DrainingPostroll            = 0U;
        eng->PostrollUrbsRemaining       = 0U;
        eng->PostrollUrbMs               = 0U;
        eng->PostrollFadeRemainingFrames = 0U;
    } else {
        eng->SubmittedFrameIndex          = DevCtx->Ks.CompletedFrames;
        eng->SafeReadFrameIndex           = DevCtx->Ks.CompletedFrames;
        DevCtx->Ks.SubmitRingCursorFrames = DevCtx->Ks.PlayRingCursorFrames;
        NuddcKsPublishPosSnapLocked(DevCtx, FALSE);
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

/* Non-paged .text stop-time PPM cache flush guard (Item B1: 0 B Hot-6 growth, <= 0 B PAGE growth) */
_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcStreamStopFlushPpmCacheLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ LONG PrevStreamState,
    _In_ BOOLEAN ForSuspend,
    _In_ BOOLEAN MarkErrorState
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (NuddcShouldFlushPpmCacheOnStop(
            (int32_t)PrevStreamState,
            ForSuspend ? 1U : 0U,
            MarkErrorState ? 1U : 0U,
            (ReadAcquire(&DevCtx->HardwarePresent) != 0) ? 1U : 0U,
            eng->Pacing.CaptureRemaining,
            eng->Pacing.SeedVerifyPending,
            eng->Pacing.SeedRejected,
            eng->Pacing.FeedbackValidCount,
            eng->ConsecutiveFbErrors,
            eng->FbContigConsecEmptyWin,
            eng->FbSparseConsecZeroLen) != 0) {
        NuddcStorePpmCacheLocked(DevCtx, eng->ActiveRateSlot, eng->Pacing.Rate16_48, FALSE);
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) BOOLEAN
NuddcStreamReclampIdleTuningCommitLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ const NUDDC_TUNING_PARAMS* Clamped,
    _In_ BOOLEAN PublishToAsioShm,
    _In_ uint32_t AsioShmUrbOverride,
    _In_ uint32_t AsioShmQueueOverride
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (!NuddcTryCommitTuningLocked(eng, Clamped->TuningGeneration, Clamped)) {
        KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
        return FALSE;
    }
    eng->ShmUrbMetaDirty = 1U;
    if (PublishToAsioShm) {
        NuddcPublishTuningToShmExLocked(
            DevCtx,
            FALSE,
            ReadAcquire(&DevCtx->ActiveStreamOwner),
            AsioShmUrbOverride,
            AsioShmQueueOverride
        );
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
    return TRUE;
}

/* =========================================================================
 * Stream START / STOP / DRAIN (PASSIVE_LEVEL, PAGE-resident, Caller holds ControlLock)
 * ========================================================================= */

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcStreamStart(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PNUDDC_HOT_RUNTIME   hot   = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng   = &hot->Engine;
    LONG                 owner = ReadAcquire(&DevCtx->ActiveStreamOwner);
    NUDDC_SHM_HEADER*    hdr   = (owner == NUDDC_OWNER_ASIO)
                               ? (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa
                               : NULL;
    NTSTATUS             status;
    LONG                 curState;
    uint32_t             targetQueue = 0U;
    ULONG                curFrame    = 0UL;
    uint32_t             i;

    PAGED_CODE();

    if (ReadAcquire(&DevCtx->HardwarePresent) == 0 || ReadAcquire(&DevCtx->DeviceInD0) == 0) {
        return STATUS_DEVICE_REMOVED;
    }

    curState = ReadAcquire(&DevCtx->StreamState);
    if (curState == NUDDC_STATE_RUNNING) {
        return STATUS_SUCCESS;
    }

    if (owner == NUDDC_OWNER_ASIO) {
        if (curState != NUDDC_STATE_READY || hdr == NULL || eng->SampleRateHz == 0U) {
            return STATUS_INVALID_DEVICE_STATE;
        }
    } else if (owner == NUDDC_OWNER_WASAPI) {
        if (DevCtx->Ks.BufferAttached == 0U ||
            DevCtx->Ks.WaveRtKernelVa == NULL ||
            DevCtx->Ks.BufferFrames == 0U ||
            eng->SampleRateHz == 0U) {
            return STATUS_INVALID_DEVICE_STATE;
        }
    } else {
        return STATUS_INVALID_DEVICE_STATE;
    }

    /* Verify/reprogram Clock Source 41 as needed and ensure IF 1 active Alt & pipes */
    status = NuddcCtrlEnsureClockAndAlt(DevCtx, eng->SampleRateHz, &eng->ActiveAltCap, TRUE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* Ensure both USB pipe I/O targets are in Started state (return to Alt 0 on failure) */
    if (DevCtx->OutIoTarget == NULL || DevCtx->FbIoTarget == NULL) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto FailReturnAlt0;
    }
    status = WdfIoTargetStart(DevCtx->OutIoTarget);
    if (!NT_SUCCESS(status)) {
        goto FailReturnAlt0;
    }
    status = WdfIoTargetStart(DevCtx->FbIoTarget);
    if (!NT_SUCCESS(status)) {
        goto FailReturnAlt0;
    }

    /* Allocate or reuse pre-allocated Isoch OUT & FB IN pools (<4GB DMA, PartialMdl2, SparseUrb) */
    status = NuddcStreamAllocPools(DevCtx);
    if (!NT_SUCCESS(status)) {
        goto FailReturnAlt0;
    }

    /* Reset ASIO consumer counters (keep producer preroll intact) */
    if (owner == NUDDC_OWNER_ASIO) {
        NuddcShmResetRingIndices(DevCtx);
    }

    /* Clamp tuning & initialize pacing/PPM cache at PASSIVE_LEVEL (zero PAGE calls under SpinLock) */
    {
        NUDDC_PACING_STATE initPacing;
        BOOLEAN            committed = FALSE;
        uint32_t           attempt;

        for (attempt = 0U; attempt < 16U; ++attempt) {
            NUDDC_LIVE_TUNING_SNAPSHOT snap;
            NUDDC_TUNING_PARAMS        clamped;
            int8_t                     rateSlot;
            uint8_t                    ppmCacheHit = 0U;

            NuddcStreamLiveTuningSnapshotLocked(DevCtx, &snap);
            clamped = snap.ActiveTuning;
            clamped.RateChangePrerollMs = snap.Cas.RequestedPrerollMs;
            NuddcKernelClampTuningForSession(
                &clamped,
                eng->SampleRateHz,
                (owner == NUDDC_OWNER_WASAPI) ? TRUE : FALSE,
                snap.Cas.KsBufferFrames,
                snap.Cas.KsNotificationCount,
                snap.Cas.KsPacketMode,
                snap.Cas.KsFrameStrideBytes
            );

            NuddcPacingInit(
                &initPacing,
                eng->SampleRateHz,
                eng->ActiveAltCap.OutMaxPacketSize,
                clamped.FeedbackCaptureFrames
            );
            C_ASSERT(NUDDC_FB_SPARSE_STRIDE_MS == NUDDC_FB_WINDOW_DEDUP_MS);
            NuddcPacingSetFbIntervalMs(&initPacing, NUDDC_FB_WINDOW_DEDUP_MS);
            rateSlot = (int8_t)NuddcPacingSampleRateToSlot(eng->SampleRateHz);
            if ((clamped.ExtFlags & NUDDC_EXT_REQ_PPM_CACHE) != 0U &&
                rateSlot >= 0 &&
                rateSlot < (int8_t)NUDDC_PACING_RATE_CACHE_SLOTS) {
                int64_t seedRate = NuddcPacingResolveCacheSeed16_48(
                    eng->SampleRateHz,
                    DevCtx->CachedRate16_48,
                    DevCtx->CachedRateValid,
                    DevCtx->CachedFamilyBase16_48,
                    DevCtx->CachedFamilyValid
                );
                if (seedRate > 0LL &&
                    NuddcPacingSeedFromCachedRate(&initPacing, seedRate)) {
                    ppmCacheHit = 1U;
                }
            }

            {
                uint32_t prerollFrames = 0U;
                uint32_t asioRingCap   = DevCtx->Shm.ConfiguredRingCapFrames;

                if (DevCtx->RateChangedSinceLastPlay != 0U &&
                    clamped.RateChangePrerollMs > 0U) {
                    prerollFrames = (uint32_t)(
                        ((uint64_t)eng->SampleRateHz * (uint64_t)clamped.RateChangePrerollMs) / 1000ULL
                    );
                }
                if (asioRingCap < 4096U ||
                    asioRingCap > NUDDC_RING_CAPACITY_FRAMES ||
                    (asioRingCap & (asioRingCap - 1U)) != 0U) {
                    asioRingCap = NUDDC_RING_CAPACITY_FRAMES;
                }

                if (NuddcStreamStartInitStateLocked(
                        DevCtx,
                        owner,
                        hdr,
                        &clamped,
                        &initPacing,
                        rateSlot,
                        ppmCacheHit,
                        prerollFrames,
                        asioRingCap,
                        &targetQueue)) {
                    committed = TRUE;
                    break;
                }
            }
            YieldProcessor();
        }
        if (!committed) {
            NUDDC_LOG_WARN("NuddcStreamStart CAS exhausted after 16 retries");
            status = STATUS_RETRY;
            goto FailReturnAlt0;
        }
    }

    /* Hold PowerRequestSystemRequired during active playback (symmetric clear in StopAndDrain) */
    if (DevCtx->PowerRequest != NULL && !DevCtx->SystemPowerRequestActive) {
        if (NT_SUCCESS(PoSetPowerRequest(DevCtx->PowerRequest, PowerRequestSystemRequired))) {
            DevCtx->SystemPowerRequestActive = TRUE;
        }
    }

    /*
     * Query current 1 ms USB frame number IMMEDIATELY before seeding & launching URBs
     * (after PoSetPowerRequest and init work) so tight StartMarginFrames never expire.
     */
    if (DevCtx->HasBusInterface) {
        status = DevCtx->BusInterface.QueryBusTime(DevCtx->BusInterface.BusContext, &curFrame);
    } else {
        status = WdfUsbTargetDeviceRetrieveCurrentFrameNumber(DevCtx->UsbDevice, &curFrame);
    }

    /* Establish running bias = 1 so drain event cannot fire prematurely */
    KeClearEvent(&eng->AllUrbsDrainedEvent);
    InterlockedExchange(&hot->DrainLine.TotalActiveUrbCount, 1);
    eng->RunningBiasActive = 1U;
    WriteRelease(&DevCtx->StreamingEp0ControlCount, 0L);

    /*
     * Atomically enter RUNNING, enforce active pool ceilings (TA-T1-1 Trap 1B),
     * sync derived flags, and seed initial OUT/FB frames BEFORE launching FB URBs.
     */
    NuddcStreamStartSeedFramesLocked(DevCtx, hdr, NT_SUCCESS(status) ? TRUE : FALSE, curFrame);

    /* Launch 2 rotating Feedback IN URBs (EP 0x81, Sparse 1-pkt or contiguous phase-aligned) */
    for (i = 0U; i < NUDDC_FB_URB_SLOTS; ++i) {
        NUDDC_FB_SUBMIT_PLAN fbPlan;

        if (ReadAcquire(&DevCtx->StreamState) != NUDDC_STATE_RUNNING ||
            !NuddcStreamStartFbSlotLocked(DevCtx, i, &fbPlan)) {
            NUDDC_LOG_ERR("Initial Feedback URB %u prepare/state failed", i);
            goto FailStopAndDrain;
        }

        InterlockedIncrement(&hot->DrainLine.TotalActiveUrbCount);
        if (!NuddcDispatchPreparedFbSlot(&fbPlan, 0U)) {
            (void)NuddcStreamStartFbSlotLocked(DevCtx, i, NULL);
            NuddcReleaseActiveUrbRef(hot);
            NUDDC_LOG_ERR("Initial Feedback URB %u submit failed", i);
            goto FailStopAndDrain;
        }
    }

    /*
     * Atomically reserve and prepare ALL initial targetQueue OUT slots in a SINGLE SpinLock
     * hold BEFORE sending any OUT URB, then publish WASAPI PosSnap with IsRunning=1.
     */
    {
        NUDDC_OUT_SUBMIT_PLAN plans[NUDDC_OUT_URB_SLOTS];
        uint32_t              planCount     = 0U;
        uint32_t              refsToRelease = 0U;
        BOOLEAN               shouldSignal  = FALSE;
        BOOLEAN               prepOk;

        prepOk = NuddcStreamStartPrepOutBatchLocked(
            DevCtx,
            owner,
            hdr,
            plans,
            &planCount,
            &refsToRelease,
            &shouldSignal,
            &targetQueue
        );

        NuddcReleaseActiveUrbRefs(hot, refsToRelease);

        if (!prepOk) {
            NUDDC_LOG_ERR("Initial OUT URB batch prepare failed");
            goto FailStopAndDrain;
        }

        /* Dispatch all reserved OUT slots FIRST outside SpinLock; roll back ALL remaining on fail */
        for (i = 0U; i < planCount; ++i) {
            BOOLEAN  aborted        = (ReadAcquire(&DevCtx->StreamState) != NUDDC_STATE_RUNNING) ? TRUE : FALSE;
            uint32_t dispRes        = (!aborted) ? NuddcDispatchPreparedOutSlot(&plans[i], 0U) : 0U;
            BOOLEAN  chainedInvalid = ((dispRes & NUDDC_DISPATCH_CHAINED_INVALID) != 0U) ? TRUE : FALSE;
            BOOLEAN  sent           = ((dispRes & NUDDC_DISPATCH_SENT) != 0U) ? TRUE : FALSE;

            if (!aborted && !sent && chainedInvalid && plans[i].UseChainedMdl != 0U) {
                sent = NuddcRetryChainedOutFallback(DevCtx, &plans[i]);
            }

            if (aborted || !sent) {
                NuddcStreamStartRollbackOutBatchLocked(DevCtx, hdr, plans, i, planCount, chainedInvalid);
                NuddcReleaseActiveUrbRefs(hot, planCount - i);

                NUDDC_LOG_ERR("Initial OUT URB %u dispatch failed/aborted (aborted=%u)",
                    i, (unsigned)aborted);
                goto FailStopAndDrain;
            }
        }

        if (owner == NUDDC_OWNER_ASIO && shouldSignal && DevCtx->Shm.NotifyEvent != NULL) {
            KeSetEvent(DevCtx->Shm.NotifyEvent, IO_NO_INCREMENT, FALSE);
        }
    }

    /* Rate-change pre-roll flag consumed cleanly once stream is running */
    DevCtx->RateChangedSinceLastPlay = 0U;

    NUDDC_LOG_INFO("Stream STARTED: owner=%ld, rate=%u Hz, UrbMs=%u, Queue=%u, FbMs=%u, ZC=%u, Sparse=%u, PpmHit=%u, Preroll=%u",
        owner,
        eng->SampleRateHz,
        eng->ActiveTuning.EffectiveUrbMs,
        targetQueue,
        eng->ActiveTuning.EffectiveFbUrbMs,
        eng->ActiveTuning.ZeroCopyMode,
        (unsigned)eng->FbSparseActive,
        (unsigned)eng->PpmCacheHit,
        eng->PrerollFramesRemaining);

    return STATUS_SUCCESS;

FailStopAndDrain:
    {
        uint32_t stopFlags = NUDDC_STOP_FLAG_SUPPRESS_WAKE;
        if (ReadAcquire(&DevCtx->HardwarePresent) != 0 &&
            ReadAcquire(&DevCtx->DeviceInD0) != 0) {
            stopFlags |= NUDDC_STOP_FLAG_RETURN_ALT0;
        }
        NuddcStreamStopAndDrainInternal(DevCtx, stopFlags);
    }
    return STATUS_IO_DEVICE_ERROR;

FailReturnAlt0:
    if (eng->PoolAllocated != 0U) {
        NuddcStreamFreePools(DevCtx);
    }
    if (DevCtx->AsOutInterface != NULL &&
        DevCtx->CurrentAsAltSetting != 0U &&
        ReadAcquire(&DevCtx->HardwarePresent) != 0 &&
        ReadAcquire(&DevCtx->DeviceInD0) != 0) {
        (void)NuddcCtrlSelectAsAltSetting(DevCtx, 0U, NULL);
    }
    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcStreamSetTelemetryLease(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDFFILEOBJECT FileObject,
    _In_ BOOLEAN Enable
)
{
    PAGED_CODE();
    return NuddcStreamUpdateFileLeaseLocked(
        DevCtx,
        FileObject,
        Enable ? NUDDC_LEASE_MODE_ACQUIRE : NUDDC_LEASE_MODE_RELEASE
    );
}

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcStreamStopAndDrainInternal(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t StopFlags
)
{
    PNUDDC_HOT_RUNTIME   hot               = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng               = &hot->Engine;
    BOOLEAN              returnToAlt0      = ((StopFlags & NUDDC_STOP_FLAG_RETURN_ALT0)   != 0U) ? TRUE : FALSE;
    BOOLEAN              markErrorState    = ((StopFlags & NUDDC_STOP_FLAG_MARK_ERROR)    != 0U) ? TRUE : FALSE;
    BOOLEAN              gracefulPostroll  = ((StopFlags & NUDDC_STOP_FLAG_GRACEFUL)      != 0U) ? TRUE : FALSE;
    BOOLEAN              keepPoolsForReuse = ((StopFlags & NUDDC_STOP_FLAG_KEEP_POOLS)    != 0U) ? TRUE : FALSE;
    BOOLEAN              forSuspend        = ((StopFlags & NUDDC_STOP_FLAG_FOR_SUSPEND)   != 0U) ? TRUE : FALSE;
    uint8_t              suppressWake      = ((StopFlags & NUDDC_STOP_FLAG_SUPPRESS_WAKE) != 0U) ? 1U : 0U;
    LONG                 prevOwner         = ReadAcquire(&DevCtx->ActiveStreamOwner);
    LONG                 prevState         = NUDDC_STATE_CLOSED;
    BOOLEAN              doGraceful        = FALSE;
    BOOLEAN              drainedNaturally  = FALSE;
    BOOLEAN              keepPools         = FALSE;
    uint32_t             postrollTimeoutMs = 60U;

    PAGED_CODE();

    /* 1. Pre-compute ~2 ms PCM C1 smoothstep fade length & Q30 step in PAGE (0 for DSD), then enter STOPPING */
    {
        BOOLEAN  isPcm       = (eng->FormatTag != NUDDC_FMT_DSD_U32_BE &&
                                eng->FormatTag != NUDDC_FMT_DSD_U32_LE) ? TRUE : FALSE;
        uint32_t fadeFrames  = (isPcm && eng->SampleRateHz > 0U)
                             ? ((eng->SampleRateHz * 2U) / 1000U)
                             : 0U;
        uint32_t fadeStepQ30 = 0U;
        uint32_t drainMs     = 0U;

        if (fadeFrames > 0U && fadeFrames < 16U) {
            fadeFrames = 16U;
        }
        if (fadeFrames > 0U) {
            fadeStepQ30 = NuddcSmoothstepCalcStepQ30(fadeFrames);
            if (fadeStepQ30 == 0U) {
                fadeFrames = 0U;
            }
        }
        doGraceful = NuddcStreamStopBeginLocked(
            DevCtx,
            prevOwner,
            (gracefulPostroll && returnToAlt0 && !markErrorState) ? TRUE : FALSE,
            forSuspend,
            fadeFrames,
            fadeStepQ30,
            &drainMs,
            &prevState
        );
        if (doGraceful) {
            uint32_t tMs = drainMs + 32U;
            if (tMs < 60U) {
                tMs = 60U;
            } else if (tMs > 200U) {
                tMs = 200U;
            }
            postrollTimeoutMs = tMs;
        }
    }

    /*
     * 2. Graceful post-roll natural drain (dynamic bounded [60..200] ms wait):
     *    Drop RunningBiasActive so TotalActiveUrbCount reaches 0 once all post-roll OUT
     *    and remaining FB URBs complete naturally (ZERO WdfIoTargetPurge mid-TRB abort!).
     *    If timeout expires (e.g., surprise unplug raced in), immediately fall through to
     *    WdfIoTargetPurgeIoAndWait + infinite drain wait.
     */
    if (doGraceful) {
        LARGE_INTEGER postrollTimeout;
        NTSTATUS      waitStatus;

        eng->RunningBiasActive = 0U;
        NuddcReleaseActiveUrbRef(hot);

        postrollTimeout.QuadPart = -((LONGLONG)postrollTimeoutMs) * 10000LL; /* relative timeout (100 ns units) */
        waitStatus = KeWaitForSingleObject(
            &eng->AllUrbsDrainedEvent,
            Executive,
            KernelMode,
            FALSE,
            &postrollTimeout
        );
        drainedNaturally = (waitStatus == STATUS_SUCCESS) ? TRUE : FALSE;

        /* Stop any further post-roll submissions before fallback purge (or tidy up after drain) */
        NuddcStreamStopActionLocked(DevCtx, NUDDC_STOP_ACTION_CLEAR_POSTROLL);
    }

    /*
     * 4. Purge both USB pipe I/O targets and wait until 100% of in-flight URBs have completed
     *    (skipped completely when graceful post-roll drained all URBs naturally!).
     */
    if (!drainedNaturally) {
        if (DevCtx->OutIoTarget != NULL) {
            WdfIoTargetPurge(DevCtx->OutIoTarget, WdfIoTargetPurgeIoAndWait);
        }
        if (DevCtx->FbIoTarget != NULL) {
            WdfIoTargetPurge(DevCtx->FbIoTarget, WdfIoTargetPurgeIoAndWait);
        }

        if (eng->RunningBiasActive != 0U) {
            eng->RunningBiasActive = 0U;
            NuddcReleaseActiveUrbRef(hot);
            (void)KeWaitForSingleObject(
                &eng->AllUrbsDrainedEvent,
                Executive,
                KernelMode,
                FALSE,
                NULL
            );
        } else if (doGraceful) {
            /* RunningBiasActive was already dropped above; wait for purged URBs to finish */
            (void)KeWaitForSingleObject(
                &eng->AllUrbsDrainedEvent,
                Executive,
                KernelMode,
                FALSE,
                NULL
            );
        }
    }

    /* Flush final converged crystal ppm into cold DevCtx tail only on clean healthy stop (Item B1) */
    NuddcStreamStopFlushPpmCacheLocked(DevCtx, prevState, forSuspend, markErrorState);

    /*
     * 5. Pool lifecycle (0 URBs in flight, BEFORE returning to Zero-Bandwidth Alt 0):
     *    - On clean STOP/PAUSE while attached in D0: retain pre-allocated <4 GB DMA/MDL/URB
     *      pools for instant same-rate reuse and immediately call WdfRequestReuse to detach
     *      every WDFREQUEST from the outgoing WDFUSBPIPE objects before Alt 0 tears them down.
     *    - On close, error, D0Exit, SurpriseRemoval, or ReleaseHardware: free 100% -> 0 KB.
     */
    keepPools = (keepPoolsForReuse &&
                 !markErrorState &&
                 returnToAlt0 &&
                 ReadAcquire(&DevCtx->HardwarePresent) != 0 &&
                 ReadAcquire(&DevCtx->DeviceInD0) != 0) ? TRUE : FALSE;
    if (eng->PoolAllocated != 0U) {
        if (keepPools) {
            NuddcStreamResetPoolsForIdleReuse(DevCtx);
        } else {
            NuddcStreamFreePools(DevCtx);
        }
    }

    /* 6. Release sleep-prevention power request symmetrically */
    if (DevCtx->PowerRequest != NULL && DevCtx->SystemPowerRequestActive) {
        (void)PoClearPowerRequest(DevCtx->PowerRequest, PowerRequestSystemRequired);
        DevCtx->SystemPowerRequestActive = FALSE;
    }

    /* 7. Return IF 1 to Zero-Bandwidth Alt 0 when device is still attached */
    if (returnToAlt0 && DevCtx->AsOutInterface != NULL && DevCtx->CurrentAsAltSetting != 0U) {
        (void)NuddcCtrlSelectAsAltSetting(DevCtx, 0U, NULL);
    }

    /*
     * 8. Sync paused WASAPI submission frontier & 0-DIV cursor, publish PosSnap
     *    (IsRunning=0, rewound SubmitRingCursorFrames), preserving ResetEpoch & ProdLine,
     *    release ActiveStreamOwner = NONE BEFORE idle reclamp so concurrent SET_TUNING_LIVE
     *    cannot race in and re-apply WaveRT clamps after idle reclamp completes, then
     *    restore unclamped RequestedPrerollMs / idle tuning.
     */
    if (prevOwner == NUDDC_OWNER_WASAPI) {
        NuddcStreamStopActionLocked(DevCtx, NUDDC_STOP_ACTION_RESTORE_WASAPI);
    }
    WriteRelease(&DevCtx->ActiveStreamOwner, NUDDC_OWNER_NONE);
    if (prevOwner == NUDDC_OWNER_WASAPI) {
        NuddcStreamReclampIdleTuning(DevCtx, TRUE);
    }

    /* 9. Finalize stream state and wake waiting ASIO / WASAPI clients (KA-2 cross-owner isolation) */
    {
        NUDDC_SHM_HEADER* asioHdr = (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa;
        uint8_t           hwGone  = (ReadAcquire(&DevCtx->HardwarePresent) == 0) ? 1U : 0U;
        uint8_t           markErr = markErrorState ? 1U : 0U;
        uint8_t           forSusp = forSuspend ? 1U : 0U;

        if (forSuspend && !markErrorState && DevCtx->Shm.StreamOwnerFile != NULL) {
            /* Park ASIO cleanly in SUSPENDED without signaling NotifyEvent until D0Entry */
            WriteRelease(&DevCtx->StreamState, NUDDC_STATE_SUSPENDED);
            if (asioHdr != NULL) {
                WriteRelease((volatile LONG*)&asioHdr->Consumer.StreamState, NUDDC_STATE_SUSPENDED);
            }
        } else if (markErrorState) {
            if (DevCtx->Shm.StreamOwnerFile != NULL || DevCtx->Ks.StreamOpen) {
                WriteRelease(&DevCtx->StreamState, NUDDC_STATE_ERROR);
                if (asioHdr != NULL &&
                    NuddcShouldMarkAsioShmErrorOnStop((int32_t)prevOwner, hwGone) != 0) {
                    WriteRelease((volatile LONG*)&asioHdr->Consumer.StreamState, NUDDC_STATE_ERROR);
                }
            }
        } else if (DevCtx->Shm.StreamOwnerFile != NULL) {
            LONG nextState = DevCtx->Shm.FormatConfigured ? NUDDC_STATE_READY : NUDDC_STATE_OPENED;
            WriteRelease(&DevCtx->StreamState, nextState);
            if (prevOwner == NUDDC_OWNER_ASIO && asioHdr != NULL) {
                WriteRelease((volatile LONG*)&asioHdr->Consumer.StreamState, nextState);
            }
        } else {
            WriteRelease(&DevCtx->StreamState, NUDDC_STATE_CLOSED);
        }

        if (NuddcShouldSignalAsioOnStopEx(forSusp, (int32_t)prevOwner, markErr, hwGone, suppressWake) != 0 &&
            DevCtx->Shm.NotifyEvent != NULL) {
            KeSetEvent(DevCtx->Shm.NotifyEvent, IO_NO_INCREMENT, FALSE);
        }
        if (NuddcShouldSignalWaveRtOnStopEx((int32_t)prevOwner, markErr, hwGone, suppressWake) != 0) {
            NuddcKsSignalAllNotifyEvents(DevCtx);
        }
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamStopAndDrain(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN ReturnToAlt0,
    _In_ BOOLEAN MarkErrorState,
    _In_ BOOLEAN GracefulPostroll,
    _In_ BOOLEAN KeepPoolsForReuse
)
{
    uint32_t stopFlags = 0U;

    PAGED_CODE();

    if (ReturnToAlt0) {
        stopFlags |= NUDDC_STOP_FLAG_RETURN_ALT0;
    }
    if (MarkErrorState) {
        stopFlags |= NUDDC_STOP_FLAG_MARK_ERROR;
    }
    if (GracefulPostroll) {
        stopFlags |= NUDDC_STOP_FLAG_GRACEFUL;
    }
    if (KeepPoolsForReuse) {
        stopFlags |= NUDDC_STOP_FLAG_KEEP_POOLS;
    }
    NuddcStreamStopAndDrainInternal(DevCtx, stopFlags);
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamSuspendAndDrain(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN ReturnToAlt0
)
{
    PAGED_CODE();
    NuddcStreamStopAndDrainInternal(
        DevCtx,
        (ReturnToAlt0 ? NUDDC_STOP_FLAG_RETURN_ALT0 : 0U) | NUDDC_STOP_FLAG_FOR_SUSPEND
    );
}

/* =========================================================================
 * Live Tuning, Idle Reclamp & Telemetry Snapshot
 * Non-paged minimal SpinLock helpers + PAGE-resident PASSIVE_LEVEL bodies.
 * ========================================================================= */

typedef struct _NUDDC_LIVE_TUNING_COMMIT_OUT {
    PKEVENT WakeEvent;
    uint8_t FbSparseActive;
    uint8_t FbSparseFallback;
    uint8_t ChainedMdlFallback;
    uint8_t PpmCacheHit;
    uint8_t CrystalLocked;
    uint8_t EffectiveActiveShiftK;
    uint8_t TelemLeaseActive;
} NUDDC_LIVE_TUNING_COMMIT_OUT;

/* Precomputed live-tuning transition bits (computed in PAGE, applied under SpinLock in .text) */
#define NUDDC_LT_RESET_EXPLICIT         0x0001U
#define NUDDC_LT_RESET_FB_SEED          0x0002U
#define NUDDC_LT_RESET_FB_WINDOW        0x0004U
#define NUDDC_LT_DISABLE_SPARSE_MODE    0x0008U
#define NUDDC_LT_DISABLE_SPARSE_REQ     0x0010U
#define NUDDC_LT_CLEAR_SPARSE_FALLBACK  0x0020U
#define NUDDC_LT_CLEAR_CHAINED_FALLBACK 0x0040U
#define NUDDC_LT_RAMP_UP                0x0080U
#define NUDDC_LT_RAMP_DOWN              0x0100U
#define NUDDC_LT_CLEAR_CRYSTAL          0x0200U
#define NUDDC_LT_WAKE_ASIO              0x0400U

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) __declspec(safebuffers) BOOLEAN
NuddcStreamLiveTuningCommitLocked(
    _In_    PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_    const NUDDC_LIVE_TUNING_SNAPSHOT* ExpectedSnap,
    _Inout_ NUDDC_TUNING_PARAMS* Updated,
    _In_    uint16_t NewRequestedPrerollMs,
    _In_    uint16_t TransFlags,
    _In_    int64_t NewMaxRateDot16_48,
    _In_    uint32_t AsioUrbOverride,
    _In_    uint32_t AsioQueueOverride,
    _Inout_ NUDDC_LIVE_TUNING_COMMIT_OUT* Out
)
{
    PNUDDC_HOT_RUNTIME         hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE       eng = &hot->Engine;
    NUDDC_LIVE_TUNING_CAS_META curCas;
    LONG                       curOwner;
    KIRQL                      oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);

    curOwner = ReadAcquire(&DevCtx->ActiveStreamOwner);
    NuddcFillLiveTuningCasLocked(DevCtx, &curCas);

    if (!NuddcLiveTuningCasStateMatches((int32_t)curCas.StreamState, (int32_t)ExpectedSnap->Cas.StreamState) ||
        !NuddcMemEqualCold(&eng->ActiveTuning, &ExpectedSnap->ActiveTuning, sizeof(NUDDC_TUNING_PARAMS)) ||
        !NuddcMemEqualCold(&curCas, &ExpectedSnap->Cas, sizeof(curCas))) {
        KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
        return FALSE;
    }

    eng->RequestedPrerollMs   = NewRequestedPrerollMs;
    Updated->TuningGeneration = eng->ActiveTuning.TuningGeneration + 1U;
    Updated->ExtFlags         = (uint16_t)(Updated->ExtFlags & NUDDC_EXT_REQ_LIVE_MASK);

    if ((TransFlags & NUDDC_LT_RESET_EXPLICIT) != 0U) {
        eng->ExplicitFrameSeeded = 0U;
    }
    if ((TransFlags & NUDDC_LT_RESET_FB_WINDOW) != 0U ||
        (eng->FbSparseActive != 0U && (TransFlags & NUDDC_LT_DISABLE_SPARSE_MODE) != 0U)) {
        TransFlags |= NUDDC_LT_RESET_FB_SEED;
        eng->FbWindowMsAccum        = 0U;
        eng->FbWindowHasValid       = 0U;
        eng->FbContigConsecEmptyWin = 0U;
    }
    if ((TransFlags & NUDDC_LT_RESET_FB_SEED) != 0U) {
        eng->FbFrameSeeded = 0U;
    }
    if ((TransFlags & NUDDC_LT_CLEAR_SPARSE_FALLBACK) != 0U) {
        eng->FbSparseFallbackLatched = 0U;
        eng->FbSparseConsecZeroLen   = 0U;
    }
    if ((TransFlags & (NUDDC_LT_DISABLE_SPARSE_MODE | NUDDC_LT_DISABLE_SPARSE_REQ)) != 0U) {
        eng->FbSparseActive = 0U;
    }
    if ((TransFlags & NUDDC_LT_CLEAR_CHAINED_FALLBACK) != 0U) {
        eng->ChainedMdlFallbackLatched = 0U;
    }

    if (curOwner == NUDDC_OWNER_ASIO && curCas.StreamState == NUDDC_STATE_RUNNING) {
        if ((TransFlags & NUDDC_LT_RAMP_UP) != 0U) {
            eng->AsioUrbRampHoldCount = 64U;
        } else if ((TransFlags & NUDDC_LT_RAMP_DOWN) != 0U) {
            eng->AsioUrbRampHoldCount = 0U;
        }
    } else {
        eng->AsioUrbRampHoldCount = 0U;
    }

    eng->Pacing.CaptureFramesConfig = Updated->FeedbackCaptureFrames;
    eng->Pacing.MaxRateDot16_48     = NewMaxRateDot16_48;
    if ((TransFlags & NUDDC_LT_CLEAR_CRYSTAL) != 0U) {
        NuddcPacingClearCrystalLock(&eng->Pacing);
        eng->Pacing.EffectiveActiveShiftK = (uint8_t)Updated->EffectiveIirShiftK;
    } else if (eng->Pacing.RateDot16_48 > NewMaxRateDot16_48) {
        eng->Pacing.RateDot16_48 = NewMaxRateDot16_48;
    } else if (eng->Pacing.RateDot16_48 < -NewMaxRateDot16_48) {
        eng->Pacing.RateDot16_48 = -NewMaxRateDot16_48;
    }

    NuddcCopyMemScalar(&eng->ActiveTuning, Updated, sizeof(*Updated));
    NuddcRefreshEngineDerivedFlagsLocked(eng);
    eng->ShmUrbMetaDirty       = 1U;
    Out->FbSparseActive        = eng->FbSparseActive;
    Out->FbSparseFallback      = eng->FbSparseFallbackLatched;
    Out->ChainedMdlFallback    = eng->ChainedMdlFallbackLatched;
    Out->PpmCacheHit           = eng->PpmCacheHit;
    Out->CrystalLocked         = eng->Pacing.CrystalLocked;
    Out->EffectiveActiveShiftK = eng->Pacing.EffectiveActiveShiftK;
    Out->TelemLeaseActive      = (eng->TelemetryLeaseCount > 0U) ? 1U : 0U;

    NuddcPublishTuningToShmExLocked(
        DevCtx,
        TRUE,
        curOwner,
        AsioUrbOverride,
        AsioQueueOverride
    );

    if (curOwner == NUDDC_OWNER_ASIO &&
        curCas.StreamState == NUDDC_STATE_RUNNING &&
        DevCtx->Shm.NotifyEvent != NULL &&
        (TransFlags & NUDDC_LT_WAKE_ASIO) != 0U) {
        Out->WakeEvent = DevCtx->Shm.NotifyEvent;
        ObReferenceObject(Out->WakeEvent);
        eng->LastNotifiedWriteIdx  = ~0ULL;
        eng->LastNotifiedThreshold = 0U;
    }

    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
    return TRUE;
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamReclampIdleTuning(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN PublishToAsioShm
)
{
    BOOLEAN  committed = FALSE;
    uint32_t attempt;

    PAGED_CODE();

    for (attempt = 0U; attempt < 16U; ++attempt) {
        NUDDC_LIVE_TUNING_SNAPSHOT snap;
        NUDDC_TUNING_PARAMS        clamped;
        uint32_t                   asioUrbOverride   = 0U;
        uint32_t                   asioQueueOverride = 0U;

        NuddcStreamLiveTuningSnapshotLocked(DevCtx, &snap);
        NuddcCopyMemScalar(&clamped, &snap.ActiveTuning, sizeof(clamped));
        clamped.RateChangePrerollMs = snap.Cas.RequestedPrerollMs;
        if (PublishToAsioShm && snap.AsioShmRateHz != snap.Cas.RateHz) {
            NUDDC_TUNING_PARAMS asioClamped;
            NuddcCopyMemScalar(&asioClamped, &clamped, sizeof(asioClamped));
            NuddcKernelTuningApplyClamp(&asioClamped, snap.AsioShmRateHz);
            asioUrbOverride   = asioClamped.EffectiveUrbMs;
            asioQueueOverride = asioClamped.EffectiveQueueCount;
        }
        NuddcKernelTuningApplyClamp(&clamped, snap.Cas.RateHz);
        if (NuddcStreamReclampIdleTuningCommitLocked(
                DevCtx,
                &clamped,
                PublishToAsioShm,
                asioUrbOverride,
                asioQueueOverride)) {
            committed = TRUE;
            break;
        }
        YieldProcessor();
    }

    if (!committed) {
        NUDDC_LOG_WARN("NuddcStreamReclampIdleTuning CAS exhausted after 16 retries");
    }
}

/* PAGE helper: apply live Sparse FB effective flag and compose ExtFlags outside SpinLock */
_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcFinalizeTuningStatusForUser(
    _Inout_ NUDDC_TUNING_PARAMS* Tuning,
    _In_ BOOLEAN ChainedMdlsSupported,
    _In_ LONG StreamState,
    _In_ uint8_t FbSparseActive,
    _In_ uint8_t FbSparseFallbackLatched,
    _In_ uint8_t ActiveZeroCopyAllowed,
    _In_ uint8_t ChainedMdlFallbackLatched,
    _In_ uint8_t PpmCacheHit,
    _In_ uint8_t CrystalLocked,
    _In_ uint8_t EffectiveActiveShiftK,
    _In_ uint8_t TelemLeaseActive
)
{
    uint16_t req = (uint16_t)(Tuning->ExtFlags & NUDDC_EXT_REQ_LIVE_MASK);
    uint16_t st  = 0U;

    PAGED_CODE();

    NuddcTuningApplySparseFbEffective(
        Tuning,
        (StreamState == NUDDC_STATE_RUNNING && FbSparseActive != 0U) ? 1U : 0U
    );

    /* Report FB_SPARSE_ACTIVE strictly from live runtime eng->FbSparseActive while RUNNING */
    if (StreamState == NUDDC_STATE_RUNNING &&
        (req & NUDDC_EXT_REQ_FB_SPARSE_1PKT) != 0U &&
        FbSparseFallbackLatched == 0U &&
        FbSparseActive != 0U) {
        st |= NUDDC_EXT_STAT_FB_SPARSE_ACTIVE;
    }
    if (FbSparseFallbackLatched != 0U) {
        st |= NUDDC_EXT_STAT_FB_SPARSE_FALLBACK;
    }
    /* Never report CHAINED_MDL_ACTIVE on non-32-bit packed WASAPI streams (copy fallback) */
    if (ChainedMdlsSupported &&
        (req & NUDDC_EXT_REQ_CHAINED_MDL) != 0U &&
        ChainedMdlFallbackLatched == 0U &&
        Tuning->ZeroCopyMode != 0U &&
        ActiveZeroCopyAllowed != 0U) {
        st |= NUDDC_EXT_STAT_CHAINED_MDL_ACTIVE;
    }
    if (ChainedMdlFallbackLatched != 0U) {
        st |= NUDDC_EXT_STAT_CHAINED_MDL_FALLBACK;
    }
    if (PpmCacheHit != 0U) {
        st |= NUDDC_EXT_STAT_PPM_CACHE_HIT;
    }
    if (StreamState == NUDDC_STATE_RUNNING && CrystalLocked != 0U) {
        st |= NUDDC_EXT_STAT_CRYSTAL_LOCKED;
        if (Tuning->FeedbackFilterMode == NUDDC_FB_FILTER_ULTRAPURE_2 &&
            EffectiveActiveShiftK >= 5U) {
            st |= NUDDC_EXT_STAT_TYPE2_ACTIVE;
        }
    }
    if (TelemLeaseActive != 0U) {
        st |= NUDDC_EXT_STAT_TELEM_LEASE_ACTIVE;
    }

    Tuning->ExtFlags = (uint16_t)(req | st);
}

static const UNICODE_STRING kValPersistedTuningV1 = RTL_CONSTANT_STRING(L"PersistedTuningV1");

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN
NuddcQueryPersistedBlobFromKey(
    _In_  WDFKEY Key,
    _Out_ NUDDC_PERSISTED_TUNING_V1* OutBlob
)
{
    ULONG    valLen  = 0UL;
    ULONG    valType = 0UL;
    NTSTATUS status;

    PAGED_CODE();

    NuddcZeroMemScalar(OutBlob, sizeof(*OutBlob));
    status = WdfRegistryQueryValue(
        Key,
        &kValPersistedTuningV1,
        sizeof(*OutBlob),
        OutBlob,
        &valLen,
        &valType
    );
    return (NT_SUCCESS(status) && valType == REG_BINARY && valLen == sizeof(*OutBlob)) ? TRUE : FALSE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN
NuddcAssignPersistedBlobToKey(
    _In_ WDFKEY Key,
    _In_ const NUDDC_PERSISTED_TUNING_V1* Blob
)
{
    NUDDC_PERSISTED_TUNING_V1 copy = *Blob;
    NTSTATUS                  status;

    PAGED_CODE();

    status = WdfRegistryAssignValue(
        Key,
        &kValPersistedTuningV1,
        REG_BINARY,
        sizeof(copy),
        &copy
    );
    return NT_SUCCESS(status) ? TRUE : FALSE;
}

/* Single PAGE unpack helper (avoids 3x FORCEINLINE NuddcTuningUnpackPersistedV1 expansion) */
_IRQL_requires_(PASSIVE_LEVEL)
_Success_(return != FALSE)
static BOOLEAN
NuddcTryLoadPersistedFromKey(
    _In_  WDFKEY Key,
    _Out_ NUDDC_TUNING_PARAMS* OutLoaded,
    _Out_ uint16_t* OutPreroll
)
{
    NUDDC_PERSISTED_TUNING_V1 blob;

    PAGED_CODE();

    if (!NuddcQueryPersistedBlobFromKey(Key, &blob)) {
        return FALSE;
    }
    NuddcZeroMemScalar(OutLoaded, sizeof(*OutLoaded));
    if (NuddcTuningUnpackPersistedV1(&blob, sizeof(blob), 44100U, OutLoaded, OutPreroll) != 0) {
        return TRUE;
    }
    NUDDC_LOG_WARN("Ignored invalid/corrupt PersistedTuningV1 blob");
    return FALSE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcTrySavePersistedToDeviceKey(
    _In_    WDFDEVICE Device,
    _In_    ULONG DeviceInstanceKeyType,
    _In_    const NUDDC_PERSISTED_TUNING_V1* Blob,
    _Inout_ PBOOLEAN InOutAnySaved
)
{
    WDFKEY   hKey = NULL;
    NTSTATUS status;

    PAGED_CODE();

    status = WdfDeviceOpenRegistryKey(
        Device,
        DeviceInstanceKeyType,
        KEY_SET_VALUE,
        WDF_NO_OBJECT_ATTRIBUTES,
        &hKey
    );
    if (NT_SUCCESS(status)) {
        if (NuddcAssignPersistedBlobToKey(hKey, Blob)) {
            *InOutAnySaved = TRUE;
        }
        WdfRegistryClose(hKey);
    }
}

/* Single PAGE wrapper avoiding 3x FORCEINLINE NuddcTuningPackPersistedV1 FNV-1a expansion */
_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcKernelPackPersistedV1(
    _In_  const NUDDC_TUNING_PARAMS* Src,
    _In_  uint16_t RequestedPrerollMs,
    _Out_ NUDDC_PERSISTED_TUNING_V1* OutBlob
)
{
    PAGED_CODE();
    NuddcZeroMemScalar(OutBlob, sizeof(*OutBlob));
    NuddcTuningPackPersistedV1(Src, RequestedPrerollMs, OutBlob);
}

/*
 * PAGE-resident kernel tuning persistence (driver persistent state + PLUGPLAY_REGKEY_DEVICE
 * + PLUGPLAY_REGKEY_DRIVER mirror for USB port swaps on iSerialNumber == 0 devices).
 * Loaded once during NuddcEvtDeviceAdd (before any stream can start), and written
 * best-effort from NuddcStreamApplyLiveTuning ONLY when persisted audio fields change
 * (LastPersistedBlob is seeded from defaults when absent so toggling TelemetryMode
 * triggers strictly zero registry I/O even on a fresh install).
 */
_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamLoadPersistedTuning(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    static const ULONG  kDevKeyTypes[2] = { PLUGPLAY_REGKEY_DEVICE, PLUGPLAY_REGKEY_DRIVER };
    WDFKEY              hKey          = NULL;
    NUDDC_TUNING_PARAMS loaded;
    uint16_t            loadedPreroll = 0U;
    BOOLEAN             loadedOk      = FALSE;
    NTSTATUS            status;
    uint32_t            k;

    PAGED_CODE();

    if (DevCtx == NULL || DevCtx->Device == NULL || DevCtx->Hot == NULL) {
        return;
    }

    NuddcZeroMemScalar(&loaded, sizeof(loaded));

    /* 1. Primary: driver-wide persistent state key (KMDF 1.25+, survives USB port swaps
     *    on iSerialNumber==0 units without stale earlier-port DEVICE blobs shadowing new saves) */
    status = WdfDriverOpenPersistentStateRegistryKey(
        WdfGetDriver(),
        KEY_READ,
        WDF_NO_OBJECT_ATTRIBUTES,
        &hKey
    );
    if (NT_SUCCESS(status)) {
        loadedOk = NuddcTryLoadPersistedFromKey(hKey, &loaded, &loadedPreroll);
        WdfRegistryClose(hKey);
    }

    /* 2. Fallbacks: PLUGPLAY_REGKEY_DEVICE (seamless upgrade) -> PLUGPLAY_REGKEY_DRIVER */
    for (k = 0U; !loadedOk && k < ARRAYSIZE(kDevKeyTypes); ++k) {
        hKey   = NULL;
        status = WdfDeviceOpenRegistryKey(
            DevCtx->Device,
            kDevKeyTypes[k],
            KEY_READ,
            WDF_NO_OBJECT_ATTRIBUTES,
            &hKey
        );
        if (NT_SUCCESS(status)) {
            loadedOk = NuddcTryLoadPersistedFromKey(hKey, &loaded, &loadedPreroll);
            WdfRegistryClose(hKey);
        }
    }

    if (loadedOk) {
        DevCtx->Hot->Engine.ActiveTuning       = loaded;
        DevCtx->Hot->Engine.RequestedPrerollMs = loadedPreroll;
        NuddcRefreshEngineDerivedFlagsLocked(&DevCtx->Hot->Engine);
        NUDDC_LOG_INFO("Loaded persisted tuning V1 (URB=%u Q=%u K=%u Simd=%u Preroll=%u Ext=0x%04X)",
            loaded.UrbMs, loaded.UrbQueueCount, loaded.FeedbackIirShiftK,
            loaded.AsioSimdMode, (unsigned)loadedPreroll, (unsigned)loaded.ExtFlags);
    }

    /* Seed LastPersistedBlob from active (loaded or default) state so telemetry-only writes skip I/O */
    NuddcKernelPackPersistedV1(
        &DevCtx->Hot->Engine.ActiveTuning,
        DevCtx->Hot->Engine.RequestedPrerollMs,
        &DevCtx->LastPersistedBlob
    );
    DevCtx->HasPersistedBlob = TRUE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcStreamPersistTuningIfChanged(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    NUDDC_LIVE_TUNING_SNAPSHOT snap;
    NUDDC_PERSISTED_TUNING_V1  blob;
    WDFKEY                     hKey     = NULL;
    NTSTATUS                   status;
    BOOLEAN                    anySaved = FALSE;

    PAGED_CODE();

    if (DevCtx == NULL || DevCtx->Device == NULL || DevCtx->Hot == NULL) {
        return;
    }

    (void)KeWaitForSingleObject(&DevCtx->PersistLock, Executive, KernelMode, FALSE, NULL);

    /* Re-snapshot latest committed ActiveTuning under PersistLock so concurrent callers never regress */
    NuddcStreamLiveTuningSnapshotLocked(DevCtx, &snap);
    NuddcKernelPackPersistedV1(&snap.ActiveTuning, snap.Cas.RequestedPrerollMs, &blob);

    if (!DevCtx->HasPersistedBlob ||
        RtlCompareMemory(&DevCtx->LastPersistedBlob, &blob, sizeof(blob)) != sizeof(blob)) {
        /* 1 & 2. Device hardware key + driver software key mirror */
        NuddcTrySavePersistedToDeviceKey(DevCtx->Device, PLUGPLAY_REGKEY_DEVICE, &blob, &anySaved);
        NuddcTrySavePersistedToDeviceKey(DevCtx->Device, PLUGPLAY_REGKEY_DRIVER, &blob, &anySaved);

        /* 3. Mirror to driver-wide persistent state key (survives USB port swaps) */
        status = WdfDriverOpenPersistentStateRegistryKey(
            WdfGetDriver(),
            KEY_WRITE,
            WDF_NO_OBJECT_ATTRIBUTES,
            &hKey
        );
        if (NT_SUCCESS(status)) {
            if (NuddcAssignPersistedBlobToKey(hKey, &blob)) {
                anySaved = TRUE;
            }
            WdfRegistryClose(hKey);
        }

        if (anySaved) {
            DevCtx->LastPersistedBlob = blob;
            DevCtx->HasPersistedBlob  = TRUE;
        }
    }

    (void)KeSetEvent(&DevCtx->PersistLock, IO_NO_INCREMENT, FALSE);
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcStreamApplyLiveTuning(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ const NUDDC_TUNING_PARAMS* Requested,
    _Out_ NUDDC_TUNING_PARAMS* EffectiveOut
)
{
    NUDDC_TUNING_PARAMS          updated;
    NUDDC_LIVE_TUNING_COMMIT_OUT commitOut;
    NUDDC_LIVE_TUNING_SNAPSHOT   snap;
    BOOLEAN                      explicitPreroll;
    BOOLEAN                      committed = FALSE;
    uint32_t                     attempt;

    PAGED_CODE();

    explicitPreroll = ((Requested->ExtFlags & NUDDC_EXT_REQ_PREROLL_EXPLICIT) != 0U) ? TRUE : FALSE;
    NuddcZeroMemScalar(&updated, sizeof(updated));
    NuddcZeroMemScalar(&commitOut, sizeof(commitOut));
    NuddcZeroMemScalar(&snap, sizeof(snap));

    for (attempt = 0U; attempt < 16U; ++attempt) {
        uint16_t                   reqPreroll;
        uint16_t                   newRequestedPreroll;
        uint32_t                   asioUrbOverride   = 0U;
        uint32_t                   asioQueueOverride = 0U;

        NuddcStreamLiveTuningSnapshotLocked(DevCtx, &snap);

        NuddcCopyMemScalar(&updated, Requested, sizeof(updated));
        updated.ExtFlags = (uint16_t)(updated.ExtFlags & NUDDC_EXT_REQ_LIVE_MASK);

        reqPreroll = updated.RateChangePrerollMs;
        if (reqPreroll > NUDDC_MAX_PREROLL_MS) {
            reqPreroll = (uint16_t)NUDDC_MAX_PREROLL_MS;
        }

        /* Preserve RequestedPrerollMs on GET_STATS RMW echoes while WASAPI Shared clamps preroll */
        if (explicitPreroll) {
            newRequestedPreroll = reqPreroll;
        } else if (snap.Cas.IsWasapiWithBuf != 0U &&
                   (snap.ActiveTuning.ClampedFlags & NUDDC_CLAMP_PREROLL_MS) != 0U &&
                   reqPreroll == snap.ActiveTuning.RateChangePrerollMs) {
            updated.RateChangePrerollMs = snap.Cas.RequestedPrerollMs;
            newRequestedPreroll         = snap.Cas.RequestedPrerollMs;
        } else {
            newRequestedPreroll = reqPreroll;
        }

        /*
         * H-4: Compute ASIO-clamped SHM values strictly BEFORE WASAPI WaveRT and
         * active-pool clamps so idle mapped ASIO SHM is never overwritten with
         * WASAPI-clamped EffectiveUrbMs / EffectiveQueueCount.
         */
        if (snap.Cas.IsWasapiWithBuf != 0U) {
            NUDDC_TUNING_PARAMS asioClamped;
            NuddcCopyMemScalar(&asioClamped, &updated, sizeof(asioClamped));
            NuddcKernelTuningApplyClamp(&asioClamped, snap.AsioShmRateHz);
            asioUrbOverride   = asioClamped.EffectiveUrbMs;
            asioQueueOverride = asioClamped.EffectiveQueueCount;
        }

        NuddcKernelClampTuningForSession(
            &updated,
            snap.Cas.RateHz,
            (snap.Cas.IsWasapiWithBuf != 0U) ? TRUE : FALSE,
            snap.Cas.KsBufferFrames,
            snap.Cas.KsNotificationCount,
            snap.Cas.KsPacketMode,
            snap.Cas.KsFrameStrideBytes
        );

        if (snap.Cas.StreamState == NUDDC_STATE_RUNNING || snap.Cas.StreamState == NUDDC_STATE_STOPPING) {
            (void)NuddcClampTuningToPoolCeiling(
                &updated,
                snap.Cas.PoolAllocated,
                snap.Cas.PoolMaxUrbMs,
                snap.Cas.PoolOutSlots,
                snap.Cas.PoolMaxFbUrbMs
            );
        }

        {
            const NUDDC_TUNING_PARAMS* prev       = &snap.ActiveTuning;
            uint16_t                   prevExtReq = (uint16_t)(prev->ExtFlags & NUDDC_EXT_REQ_LIVE_MASK);
            uint16_t                   newExtReq  = (uint16_t)(updated.ExtFlags & NUDDC_EXT_REQ_LIVE_MASK);
            uint16_t                   transFlags = 0U;
            int64_t                    newMaxRateDot;

            C_ASSERT(NUDDC_FB_SPARSE_STRIDE_MS == NUDDC_FB_WINDOW_DEDUP_MS);
            newMaxRateDot = NuddcPacingCalcMaxRateDot16_48(snap.Cas.RateHz, NUDDC_FB_WINDOW_DEDUP_MS);

            if (prev->StartMode == NUDDC_START_ASAP &&
                updated.StartMode == NUDDC_START_EXPLICIT_FRAME) {
                transFlags |= NUDDC_LT_RESET_EXPLICIT | NUDDC_LT_RESET_FB_SEED;
            }
            if (prev->FbPhaseAlign == 0U && updated.FbPhaseAlign != 0U) {
                transFlags |= NUDDC_LT_RESET_FB_SEED;
            }
            if (updated.EffectiveUrbMs != prev->EffectiveUrbMs ||
                ((newExtReq ^ prevExtReq) & NUDDC_EXT_REQ_FB_SPARSE_1PKT) != 0U) {
                transFlags |= NUDDC_LT_RESET_FB_WINDOW;
            }
            if (updated.StartMode != NUDDC_START_EXPLICIT_FRAME || updated.FbPhaseAlign == 0U) {
                transFlags |= NUDDC_LT_DISABLE_SPARSE_MODE;
            }
            if ((newExtReq & NUDDC_EXT_REQ_FB_SPARSE_1PKT) == 0U) {
                transFlags |= NUDDC_LT_DISABLE_SPARSE_REQ;
            } else if ((prevExtReq & NUDDC_EXT_REQ_FB_SPARSE_1PKT) == 0U) {
                transFlags |= NUDDC_LT_CLEAR_SPARSE_FALLBACK;
            }
            if ((prevExtReq & NUDDC_EXT_REQ_CHAINED_MDL) == 0U &&
                (newExtReq & NUDDC_EXT_REQ_CHAINED_MDL) != 0U) {
                transFlags |= NUDDC_LT_CLEAR_CHAINED_FALLBACK;
            }
            if (updated.EffectiveUrbMs > prev->EffectiveUrbMs) {
                transFlags |= NUDDC_LT_RAMP_UP;
            } else if (updated.EffectiveUrbMs < prev->EffectiveUrbMs) {
                transFlags |= NUDDC_LT_RAMP_DOWN;
            }
            if (updated.EffectiveIirShiftK != prev->EffectiveIirShiftK ||
                updated.FeedbackFilterMode != prev->FeedbackFilterMode) {
                transFlags |= NUDDC_LT_CLEAR_CRYSTAL;
            }
            if (updated.EffectiveUrbMs != prev->EffectiveUrbMs ||
                updated.EffectiveQueueCount != prev->EffectiveQueueCount ||
                updated.AsioSimdMode != prev->AsioSimdMode ||
                ((newExtReq ^ prevExtReq) & NUDDC_EXT_REQ_BATCH_MASK) != 0U ||
                updated.TargetAsioCpuIndex != prev->TargetAsioCpuIndex) {
                transFlags |= NUDDC_LT_WAKE_ASIO;
            }

            if (NuddcStreamLiveTuningCommitLocked(
                    DevCtx,
                    &snap,
                    &updated,
                    newRequestedPreroll,
                    transFlags,
                    newMaxRateDot,
                    asioUrbOverride,
                    asioQueueOverride,
                    &commitOut)) {
                committed = TRUE;
                break;
            }
        }
        YieldProcessor();
    }

    if (!committed) {
        NUDDC_LOG_WARN("NuddcStreamApplyLiveTuning CAS exhausted after 16 retries");
        NuddcZeroMemScalar(EffectiveOut, sizeof(NUDDC_TUNING_PARAMS));
        return STATUS_RETRY;
    }

    /* Reflect live 16 ms Sparse FB stride & compose ExtFlags status bits */
    NuddcFinalizeTuningStatusForUser(
        &updated,
        DevCtx->ChainedMdlsSupported,
        snap.Cas.StreamState,
        commitOut.FbSparseActive,
        commitOut.FbSparseFallback,
        (snap.Cas.IsWasapiWithBuf != 0U &&
         snap.Cas.KsFrameStrideBytes != NUDDC_FRAME_STRIDE_BYTES) ? 0U : 1U,
        commitOut.ChainedMdlFallback,
        commitOut.PpmCacheHit,
        commitOut.CrystalLocked,
        commitOut.EffectiveActiveShiftK,
        commitOut.TelemLeaseActive
    );

    if (commitOut.WakeEvent != NULL) {
        KeSetEvent(commitOut.WakeEvent, IO_NO_INCREMENT, FALSE);
        ObDereferenceObjectDeferDelete(commitOut.WakeEvent);
    }

    /* Best-effort PAGE registry persistence (skips I/O if only TelemetryMode changed) */
    NuddcStreamPersistTuningIfChanged(DevCtx);

    NuddcCopyMemScalar(EffectiveOut, &updated, sizeof(NUDDC_TUNING_PARAMS));
    return STATUS_SUCCESS;
}

typedef struct _NUDDC_STATS_RAW_SNAP {
    NUDDC_STATS_OUT Out;                       /*   0..231 (232B) */
    uint64_t        DpcIntervalCount;          /* 232..239 */
    uint64_t        DpcIntervalSumUs_x100;     /* 240..247 */
    uint8_t         FbSparseActive;            /* 248 */
    uint8_t         FbSparseFallbackLatched;   /* 249 */
    uint8_t         ChainedMdlFallbackLatched; /* 250 */
    uint8_t         PpmCacheHit;               /* 251 */
    uint8_t         CrystalLocked;             /* 252 */
    uint8_t         EffectiveActiveShiftK;     /* 253 */
    uint8_t         TelemLeaseActive;          /* 254 */
    uint8_t         KsAttached;                /* 255 */
    uint8_t         KsFrameStrideBytes;        /* 256 */
    uint8_t         Reserved[7];               /* 257..263: Exact 264B */
} NUDDC_STATS_RAW_SNAP;
C_ASSERT(sizeof(NUDDC_STATS_RAW_SNAP) == 264);

/* Compact 264B SpinLock snapshot (0 XMM, 0 DIV; zero-init & 64-bit div stay in PAGE NuddcStreamGetStats) */
_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcStreamGetStatsSnapshotLocked(
    _In_    PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_    BOOLEAN ResetInterval,
    _Inout_ NUDDC_STATS_RAW_SNAP* Snap
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    uint32_t             dmaFlags = 0U;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);

    Snap->Out.StreamState                = (uint32_t)ReadAcquire(&DevCtx->StreamState);
    Snap->Out.SampleRateHz               = eng->SampleRateHz;
    Snap->Out.FormatTag                  = eng->FormatTag;
    Snap->Out.StreamOwner                = (uint32_t)ReadAcquire(&DevCtx->ActiveStreamOwner);
    Snap->Out.TotalFramesSent            = eng->TotalFramesSent;
    Snap->Out.TotalPacketsSent           = eng->TotalPacketsSent;
    Snap->Out.RingUnderrunCount          = eng->RingUnderrunCount;
    Snap->Out.DroppedPacketCount         = eng->DroppedPacketCount;
    Snap->Out.BadStartFrameCount         = eng->BadStartFrameCount;
    Snap->Out.LastUsbdStatus             = eng->LastUsbdStatus;
    Snap->Out.FeedbackValidCount         = eng->Pacing.FeedbackValidCount;
    Snap->Out.FeedbackInvalidCount       = eng->Pacing.FeedbackInvalidCount;
    Snap->Out.FeedbackOutlierCount       = eng->Pacing.FeedbackOutlierCount;
    Snap->Out.FbMin16_16                 = (eng->Pacing.FbMin16_16 == 0xFFFFFFFFU) ? 0U : eng->Pacing.FbMin16_16;
    Snap->Out.FbMax16_16                 = eng->Pacing.FbMax16_16;
    Snap->Out.FbLast16_16                = eng->Pacing.FbLast16_16;
    Snap->Out.FbJitterMaxDelta16_16      = eng->Pacing.FbJitterMaxDelta16_16;
    Snap->Out.FbSmoothed32_32            = eng->Pacing.Rate32_32;
    Snap->Out.DpcCount                   = eng->DpcCount;
    Snap->Out.DpcLastUs                  = eng->DpcLastUs;
    Snap->Out.DpcMaxUs                   = eng->DpcMaxUs;
    Snap->Out.LastDpcCpuCore             = eng->LastDpcCpuCore;
    Snap->Out.CoreMigrationCount         = eng->CoreMigrationCount;
    Snap->Out.ZeroCopyUrbCount           = eng->ZeroCopyUrbCount;
    Snap->Out.CopyFallbackUrbCount       = eng->CopyFallbackUrbCount;
    Snap->Out.FeedbackSpikeRejectedCount = eng->Pacing.FeedbackSpikeRejectedCount;
    NuddcCopyMemScalar(&Snap->Out.CurrentTuning, &eng->ActiveTuning, sizeof(eng->ActiveTuning));

    if (DevCtx->Shm.ShmIsContiguous) {
        dmaFlags |= NUDDC_DMA_FLAG_SHM_CONTIGUOUS;
    }
    if (DevCtx->Shm.ShmIsBelow4GB) {
        dmaFlags |= NUDDC_DMA_FLAG_SHM_BELOW_4GB;
    }
    if (eng->PoolAllocated != 0U) {
        if (eng->AllOutDmaContiguous != 0U) {
            dmaFlags |= NUDDC_DMA_FLAG_OUT_CONTIGUOUS;
        }
        if (eng->AllOutDmaBelow4GB != 0U) {
            dmaFlags |= NUDDC_DMA_FLAG_OUT_BELOW_4GB;
        }
        if (eng->FbDmaBelow4GB != 0U) {
            dmaFlags |= NUDDC_DMA_FLAG_FB_BELOW_4GB;
        }
    }
    if (DevCtx->Ks.BufferAttached != 0U) {
        if (DevCtx->Ks.BufferIsContiguous != 0U) {
            dmaFlags |= NUDDC_DMA_FLAG_WASAPI_CONTIGUOUS;
        }
        if (DevCtx->Ks.BufferIsBelow4GB != 0U) {
            dmaFlags |= NUDDC_DMA_FLAG_WASAPI_BELOW_4GB;
        }
        if (DevCtx->Ks.BufferNo64kSplit != 0U) {
            dmaFlags |= NUDDC_DMA_FLAG_WASAPI_NO_64K_SPLIT;
        }
    }
    Snap->Out.ContiguousDmaFlags = dmaFlags;

    Snap->DpcIntervalCount          = eng->DpcIntervalCount;
    Snap->DpcIntervalSumUs_x100     = eng->DpcIntervalSumUs_x100;
    Snap->FbSparseActive            = eng->FbSparseActive;
    Snap->FbSparseFallbackLatched   = eng->FbSparseFallbackLatched;
    Snap->ChainedMdlFallbackLatched = eng->ChainedMdlFallbackLatched;
    Snap->PpmCacheHit               = eng->PpmCacheHit;
    Snap->CrystalLocked             = eng->Pacing.CrystalLocked;
    Snap->EffectiveActiveShiftK     = eng->Pacing.EffectiveActiveShiftK;
    Snap->TelemLeaseActive          = (eng->TelemetryLeaseCount > 0U) ? 1U : 0U;
    Snap->KsAttached                = DevCtx->Ks.BufferAttached;
    Snap->KsFrameStrideBytes        = (DevCtx->Ks.BufferAttached != 0U && DevCtx->Ks.FrameStrideBytes != 0U)
                                    ? DevCtx->Ks.FrameStrideBytes
                                    : (uint8_t)NUDDC_FRAME_STRIDE_BYTES;

    if (ResetInterval) {
        C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, DroppedPacketCount) ==
                 FIELD_OFFSET(NUDDC_STREAM_ENGINE, RingUnderrunCount) + 4U);
        C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, BadStartFrameCount) ==
                 FIELD_OFFSET(NUDDC_STREAM_ENGINE, RingUnderrunCount) + 8U);
        NuddcZeroMemScalar(&eng->RingUnderrunCount, 3U * sizeof(uint32_t));
        eng->DpcIntervalCount      = 0ULL;
        eng->DpcIntervalSumUs_x100 = 0ULL;
        eng->DpcMaxUs              = 0U;
        eng->CoreMigrationCount    = 0U;
        NuddcPacingResetIntervalStats(&eng->Pacing);
    }

    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamGetStats(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN ResetInterval,
    _Out_ NUDDC_STATS_OUT* OutStats
)
{
    NUDDC_STATS_RAW_SNAP snap;
    uint8_t              activeZeroCopyAllowed;

    PAGED_CODE();

    NuddcZeroMemScalar(&snap, sizeof(snap));
    NuddcStreamGetStatsSnapshotLocked(DevCtx, ResetInterval, &snap);

    snap.Out.Ep0DebugPollsSent = ResetInterval
                               ? (uint32_t)InterlockedExchange(&DevCtx->StreamingEp0ControlCount, 0L)
                               : (uint32_t)ReadAcquire(&DevCtx->StreamingEp0ControlCount);

    snap.Out.DpcAvgUs_x100 = (snap.DpcIntervalCount > 0ULL)
                           ? (uint32_t)(snap.DpcIntervalSumUs_x100 / snap.DpcIntervalCount)
                           : 0U;

    activeZeroCopyAllowed = (snap.Out.StreamOwner == NUDDC_OWNER_WASAPI &&
                             snap.KsAttached != 0U &&
                             snap.KsFrameStrideBytes != NUDDC_FRAME_STRIDE_BYTES)
                          ? 0U : 1U;

    if (activeZeroCopyAllowed == 0U) {
        NuddcKernelTuningApplyZeroCopyStrideClamp(&snap.Out.CurrentTuning, snap.KsFrameStrideBytes);
    }
    NuddcFinalizeTuningStatusForUser(
        &snap.Out.CurrentTuning,
        DevCtx->ChainedMdlsSupported,
        (LONG)snap.Out.StreamState,
        snap.FbSparseActive,
        snap.FbSparseFallbackLatched,
        activeZeroCopyAllowed,
        snap.ChainedMdlFallbackLatched,
        snap.PpmCacheHit,
        snap.CrystalLocked,
        snap.EffectiveActiveShiftK,
        snap.TelemLeaseActive
    );

    NuddcCopyMemScalar(OutStats, &snap.Out, sizeof(*OutStats));
}

typedef struct _NUDDC_ASIO_INFO_RAW {
    LONG     ActiveOwner;
    LONG     StreamState;
    uint32_t ProdFlags;
    uint32_t EffUrbMs;
    uint32_t EffQueueCount;
    uint32_t AsioSimdMode;
    uint16_t ExtFlags;
    uint8_t  ShmMapped;
} NUDDC_ASIO_INFO_RAW;

/* Minimal non-paged SpinLock snapshot for additive PAGE IOCTL_NUDDC_GET_ASIO_INFO (0x808) */
_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcStreamGetAsioInfoSnapshotLocked(
    _In_    PNUDDC_DEVICE_CONTEXT DevCtx,
    _Inout_ NUDDC_ASIO_INFO_OUT*  OutInfo,
    _Out_   NUDDC_ASIO_INFO_RAW*  OutRaw
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    NUDDC_SHM_HEADER*    hdr;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);

    hdr                       = (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa;
    OutRaw->ActiveOwner       = ReadAcquire(&DevCtx->ActiveStreamOwner);
    OutRaw->StreamState       = ReadAcquire(&DevCtx->StreamState);
    OutRaw->EffUrbMs          = eng->ActiveTuning.EffectiveUrbMs;
    OutRaw->EffQueueCount     = eng->ActiveTuning.EffectiveQueueCount;
    OutRaw->AsioSimdMode      = eng->ActiveTuning.AsioSimdMode;
    OutRaw->ExtFlags          = eng->ActiveTuning.ExtFlags;
    OutRaw->ShmMapped         = (hdr != NULL) ? 1U : 0U;
    OutRaw->ProdFlags         = 0U;
    OutInfo->RequestedAsioCpu = eng->ActiveTuning.TargetAsioCpuIndex;

    if (hdr != NULL) {
        OutRaw->ProdFlags              = (uint32_t)ReadAcquire((volatile LONG*)&hdr->Producer.ProducerFlags);
        OutInfo->ActiveAsioCpuIndex    = (uint32_t)ReadAcquire((volatile LONG*)&hdr->Producer.ActiveAsioCpuIndex);
        OutInfo->AsioBufferFrames      = hdr->Meta.AsioBufferFrames;
        OutInfo->RingCapacityFrames    = hdr->Meta.RingCapacityFrames;
        OutInfo->SampleRateHz          = hdr->Meta.SampleRateHz;
        OutInfo->NotifyThresholdFrames = (uint32_t)ReadAcquire((volatile LONG*)&hdr->Producer.NotifyThreshold);
        OutInfo->RequestedSimdMode     = (uint32_t)ReadNoFence((volatile LONG*)&hdr->Consumer.RequestedSimdMode);
        OutInfo->ProducerBlocksDone    = (uint64_t)ReadAcquire64((volatile LONG64*)&hdr->Producer.ProducerBlocksDone);
    }

    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamGetAsioInfo(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _Out_ NUDDC_ASIO_INFO_OUT*  OutInfo
)
{
    NUDDC_ASIO_INFO_RAW raw;
    uint32_t            flags = 0U;

    PAGED_CODE();

    NuddcZeroMemScalar(OutInfo, sizeof(*OutInfo));
    OutInfo->ActiveAsioCpuIndex = NUDDC_CPU_UNCHANGED;
    OutInfo->RequestedAsioCpu   = NUDDC_CPU_UNCHANGED;
    NuddcStreamGetAsioInfoSnapshotLocked(DevCtx, OutInfo, &raw);

    if (raw.ActiveOwner == NUDDC_OWNER_ASIO && raw.StreamState == NUDDC_STATE_RUNNING) {
        OutInfo->EffectiveUrbMs      = raw.EffUrbMs;
        OutInfo->EffectiveQueueCount = raw.EffQueueCount;
    }

    flags = NuddcComposeAsioInfoFlags(
        (raw.ShmMapped != 0U) ? 1 : 0,
        OutInfo->SampleRateHz,
        OutInfo->AsioBufferFrames,
        (int)raw.ActiveOwner,
        raw.ProdFlags
    );
    if (raw.ShmMapped == 0U) {
        OutInfo->RequestedSimdMode = NUDDC_SHM_PACK_ASIO_MODE(
            raw.AsioSimdMode,
            NUDDC_EXT_GET_BATCH_CODE(raw.ExtFlags)
        );
    }

    OutInfo->Flags = flags;
}

/* =========================================================================
 * Single-Instance PAGE Wrappers (Eliminates Multi-TU Static-Inline Bloat)
 * ========================================================================= */

_IRQL_requires_(PASSIVE_LEVEL)
uint32_t
NuddcKernelSampleRateToBit(
    _In_ uint32_t RateHz
)
{
    PAGED_CODE();
    return NuddcSampleRateToBit(RateHz);
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcKernelTuningInitDefaults(
    _Out_ NUDDC_TUNING_PARAMS* Out,
    _In_ uint32_t SampleRateHz
)
{
    PAGED_CODE();
    NuddcTuningInitDefaults(Out, SampleRateHz);
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcKernelTuningApplyClamp(
    _Inout_ NUDDC_TUNING_PARAMS* Params,
    _In_ uint32_t SampleRateHz
)
{
    PAGED_CODE();
    NuddcTuningApplyClamp(Params, SampleRateHz);
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcKernelTuningApplyClampForWasapi(
    _Inout_ NUDDC_TUNING_PARAMS* Params,
    _In_ uint32_t SampleRateHz,
    _In_ uint32_t WaveRtBufferFrames,
    _In_ uint32_t NotificationCount,
    _In_ uint32_t IsPacketMode
)
{
    PAGED_CODE();
    NuddcTuningApplyClampForWasapiEx(
        Params,
        SampleRateHz,
        WaveRtBufferFrames,
        NotificationCount,
        IsPacketMode
    );
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcKernelTuningApplyZeroCopyStrideClamp(
    _Inout_ NUDDC_TUNING_PARAMS* Params,
    _In_ uint8_t FrameStrideBytes
)
{
    PAGED_CODE();
    NuddcTuningApplyZeroCopyStrideClamp(Params, FrameStrideBytes);
}

_IRQL_requires_(PASSIVE_LEVEL)
uint32_t
NuddcKernelResolveWasapiEffPacketMode(
    _In_ uint32_t SampleRateHz,
    _In_ uint32_t BufferFrames,
    _In_ uint32_t NotificationCount,
    _In_ uint32_t IsPacketMode
)
{
    PAGED_CODE();
    return NuddcResolveWasapiEffPacketModeV2(
        SampleRateHz,
        BufferFrames,
        NotificationCount,
        IsPacketMode
    );
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcKernelClampTuningForSession(
    _Inout_ NUDDC_TUNING_PARAMS* Params,
    _In_    uint32_t RateHz,
    _In_    BOOLEAN IsWasapi,
    _In_    uint32_t KsBufferFrames,
    _In_    uint32_t KsNotificationCount,
    _In_    uint8_t KsPacketMode,
    _In_    uint8_t KsFrameStrideBytes
)
{
    PAGED_CODE();

    if (IsWasapi) {
        uint32_t effPacketMode = NuddcKernelResolveWasapiEffPacketMode(
            RateHz,
            KsBufferFrames,
            KsNotificationCount,
            (uint32_t)KsPacketMode
        );
        NuddcKernelTuningApplyClampForWasapi(
            Params,
            RateHz,
            KsBufferFrames,
            KsNotificationCount,
            effPacketMode
        );
        NuddcKernelTuningApplyZeroCopyStrideClamp(Params, KsFrameStrideBytes);
    } else {
        NuddcKernelTuningApplyClamp(Params, RateHz);
    }
}
