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

/* Stack-local OUT preparation plan produced inside SpinLock and dispatched outside SpinLock (80B, 0 arrays) */
typedef struct _NUDDC_OUT_SUBMIT_PLAN {
    PNUDDC_OUT_URB_SLOT Slot;
    PMDL                ShmDmaMdl;
    PVOID               ZeroCopyVa;
    PVOID               ZeroCopyVa2;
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
C_ASSERT(sizeof(NUDDC_OUT_SUBMIT_PLAN) == 80);

/* Stack-local FB preparation plan produced inside SpinLock and dispatched outside SpinLock (40B, 0 arrays) */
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
static uint16_t
NuddcComposeExtStatusFlags(
    _In_ const NUDDC_TUNING_PARAMS* Tuning,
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
    _In_ BOOLEAN ReturnToAlt0,
    _In_ BOOLEAN MarkErrorState,
    _In_ BOOLEAN GracefulPostroll,
    _In_ BOOLEAN KeepPoolsForReuse,
    _In_ BOOLEAN ForSuspend
);

static __declspec(noinline) void
NuddcCaptureFirstDpcCoreLockedCold(
    _In_ PNUDDC_STREAM_ENGINE Eng
);

static __forceinline void
NuddcRefreshEffectiveTelemLocked(
    _Inout_ PNUDDC_STREAM_ENGINE Eng
)
{
    Eng->EffectiveTelemFull =
        (Eng->ActiveTuning.TelemetryMode == NUDDC_TELEM_FULL ||
         Eng->TelemetryLeaseCount > 0U) ? 1U : 0U;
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
static void
NuddcStreamPersistTuningIfChanged(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);

#ifdef ALLOC_PRAGMA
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
#pragma alloc_text(PAGE, NuddcComposeExtStatusFlags)
#pragma alloc_text(PAGE, NuddcQueryPersistedBlobFromKey)
#pragma alloc_text(PAGE, NuddcAssignPersistedBlobToKey)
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
#endif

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

/* Outlined cold /O1 Infra-Pace Blk16 packet filler (exact 128-pkt / 16 ms URB, 0 mul, 0 div) */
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
    uint32_t total      = 0U;
    uint32_t maxF;
    uint64_t acc;
    uint64_t rate;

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
        total      += n;
        byteOffset += n * NUDDC_FRAME_STRIDE_BYTES;
    }
    S->PhaseAcc32_32 = acc;
    return total;
}
#ifndef DBG
#pragma optimize("", on)
#endif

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

static __forceinline void
NuddcReleaseEngineLock(
    _Inout_ PKSPIN_LOCK Lock,
    _In_ BOOLEAN AtDpc,
    _In_ KIRQL OldIrql
)
{
    if (AtDpc) {
        KeReleaseSpinLockFromDpcLevel(Lock);
    } else {
        KeReleaseSpinLock(Lock, OldIrql);
    }
}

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

static __forceinline BOOLEAN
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

/* Fill buffer with repeated 32-bit silence words (PCM=0x00000000, DSD=0x69696969) */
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
        RtlZeroMemory(Dst, (SIZE_T)FrameCount * NUDDC_FRAME_STRIDE_BYTES);
    } else {
        uint32_t* p     = (uint32_t*)Dst;
        uint32_t  words = FrameCount * 2U; /* 2ch * 32-bit */
        uint32_t  i;
        for (i = 0U; i < words; ++i) {
            p[i] = SilenceWord;
        }
    }
}

/*
 * Branchless single-cache-line SafeReadFrameIndex computation across all 6 OUT slots.
 * Inactive / non-ZC slots hold ~0ULL so 6 CMOVB comparisons touch 1 L1 line (48B)
 * instead of scanning 6 x 192B OutSlots[]. Caller MUST hold Hot->LockLine.SpinLock.
 */
static __declspec(noinline) void
NuddcUpdateSafeReadLocked(
    _In_ PNUDDC_HOT_RUNTIME Hot,
    _In_opt_ NUDDC_SHM_HEADER* Hdr
)
{
    PNUDDC_STREAM_ENGINE eng;
    uint64_t             safeRead;
    const uint64_t*      zc;
    uint64_t             v;

    if (Hdr == NULL) {
        return;
    }

    eng      = &Hot->Engine;
    safeRead = eng->SubmittedFrameIndex;
    zc       = Hot->ZcLine.ZcStartFrames;

    v = zc[0]; if (v < safeRead) { safeRead = v; }
    v = zc[1]; if (v < safeRead) { safeRead = v; }
    v = zc[2]; if (v < safeRead) { safeRead = v; }
    v = zc[3]; if (v < safeRead) { safeRead = v; }
    v = zc[4]; if (v < safeRead) { safeRead = v; }
    v = zc[5]; if (v < safeRead) { safeRead = v; }

    if (safeRead > eng->SafeReadFrameIndex) {
        eng->SafeReadFrameIndex = safeRead;
        WriteRelease64((volatile LONG64*)&Hdr->Consumer.ReadFrameIndex, (LONG64)safeRead);
    }
}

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
    Hot->ZcLine.ZcStartFrames[Slot->SlotIndex] = ~0ULL;
    Slot->InUse                                = 0U;
    if (eng->ActiveOutCount > 0U) {
        eng->ActiveOutCount--;
    }
}

/* Single .text instance publishing live ActiveTuning fields to mapped ASIO SHM Consumer header */
_Use_decl_annotations_
__declspec(noinline) void
NuddcPublishTuningToShmLocked(
    PNUDDC_DEVICE_CONTEXT DevCtx,
    BOOLEAN IncludeAsioCpu
)
{
    NUDDC_SHM_HEADER* hdr = (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa;

    if (hdr != NULL) {
        const NUDDC_TUNING_PARAMS* t = &DevCtx->Hot->Engine.ActiveTuning;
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
        WriteNoFence((volatile LONG*)&hdr->Consumer.ActiveUrbMs,
            (LONG)t->EffectiveUrbMs);
        WriteNoFence((volatile LONG*)&hdr->Consumer.ActiveQueueCount,
            (LONG)t->EffectiveQueueCount);
        WriteRelease((volatile LONG*)&hdr->Consumer.ActiveTuningGen,
            (LONG)t->TuningGeneration);
    }
}

/* Pure-GPR WDF_REQUEST_REUSE_PARAMS initializer (prevents MSVC xorps/movups in hot DPC) */
static __forceinline void
NuddcInitRequestReuseParamsNoXmm(
    _Out_ PWDF_REQUEST_REUSE_PARAMS Params
)
{
    volatile uint64_t* p64 = (volatile uint64_t*)Params;

    C_ASSERT(sizeof(WDF_REQUEST_REUSE_PARAMS) == 24U);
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

/* Shared 0-DIV WASAPI completion cursor & packet counter advance under SpinLock */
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
    int family;
    int s;

    if ((uint32_t)RateSlot >= NUDDC_PACING_RATE_CACHE_SLOTS ||
        (ClearOnly == FALSE && Rate16_48 <= 0LL)) {
        return;
    }
    family = (int)RateSlot & 1;
    /* Invalidate all sibling slots in this crystal family so revisits always use fresh clock */
    for (s = family; s < (int)NUDDC_PACING_RATE_CACHE_SLOTS; s += 2) {
        DevCtx->CachedRateValid[s] = 0U;
    }
    DevCtx->CachedFamilyValid[family] = 0U;
    if (ClearOnly == FALSE) {
        DevCtx->CachedRate16_48[RateSlot]     = Rate16_48;
        DevCtx->CachedRateValid[RateSlot]     = 1U;
        DevCtx->CachedFamilyBase16_48[family] = NuddcRoundShift64(Rate16_48, (uint32_t)RateSlot >> 1);
        DevCtx->CachedFamilyValid[family]     = 1U;
    }
}
#pragma optimize("", on)

/* Feed one deduplicated 62.5 Hz feedback sample, handle seed reject & PPM cache flush */
static __declspec(noinline) void
NuddcCommitFeedbackSampleLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_ uint32_t Fb16_16,
    _In_ uint32_t EffK,
    _In_ uint32_t FilterMode,
    _In_ BOOLEAN TelemFull
)
{
    PNUDDC_STREAM_ENGINE eng = &DevCtx->Hot->Engine;

    if (NuddcPacingUpdateFeedbackEx(&eng->Pacing, Fb16_16, EffK, FilterMode) != 0) {
        int8_t rateSlot = eng->ActiveRateSlot;

        /* Invalidate all stale sibling slots & family base immediately when 2-sample verify fails */
        if (eng->Pacing.SeedRejected != 0U) {
            eng->Pacing.SeedRejected = 0U;
            eng->PpmCacheHit         = 0U;
            NuddcStorePpmCacheLocked(DevCtx, rateSlot, 0LL, TRUE);
        }

        if (TelemFull && Hdr != NULL) {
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
#pragma optimize("s", on)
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
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}
#pragma optimize("", on)

/* =========================================================================
 * Pre-allocated Isoch OUT & Feedback IN URB Pools (PASSIVE_LEVEL only)
 * ========================================================================= */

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
        RtlZeroMemory(&zeroMeta, sizeof(zeroMeta));
        NuddcStreamSetPoolMetaLocked(DevCtx, &zeroMeta, &fbContig);
    }

    for (s = 0U; s < NUDDC_OUT_URB_SLOTS; ++s) {
        PNUDDC_OUT_URB_SLOT slot = &hot->OutSlots[s];

        hot->ZcLine.ZcStartFrames[s] = ~0ULL;

        for (v = 0U; v < NUDDC_URB_SIZE_VARIANTS; ++v) {
            if (slot->UrbMem[v] != NULL) {
                WdfObjectDelete(slot->UrbMem[v]);
                slot->UrbMem[v] = NULL;
            }
            slot->UrbPtr[v] = NULL;
        }
        if (slot->Request != NULL) {
            WdfObjectDelete(slot->Request);
            slot->Request = NULL;
        }
        if (slot->PartialMdl != NULL) {
            /* Always unlink Next before MmPrepareMdlForReuse */
            slot->PartialMdl->Next = NULL;
            MmPrepareMdlForReuse(slot->PartialMdl);
            IoFreeMdl(slot->PartialMdl);
            slot->PartialMdl = NULL;
        }
        if (slot->PartialMdl2 != NULL) {
            slot->PartialMdl2->Next = NULL;
            MmPrepareMdlForReuse(slot->PartialMdl2);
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
        slot->DmaBufBytes        = 0U;
        slot->InUse              = 0U;
        slot->UsedZeroCopy       = 0U;
        slot->UsedChainedMdl     = 0U;
        slot->UsedPreroll        = 0U;
        slot->UsedPostroll       = 0U;
        slot->PoolIdxInFlight    = 0U;
        slot->DmaBufIsContiguous = 0U;
        slot->DmaBufIsBelow4GB   = 0U;
        slot->UsedExplicitFrame  = 0U;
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
        slot->DmaBuf             = NULL;
        slot->DmaBufBytes        = 0U;
        slot->StartFrameInFlight = 0U;
        slot->InUse              = 0U;
        slot->UsedExplicitFrame  = 0U;
        slot->UsedSparse1Pkt     = 0U;
        slot->PoolIdxInFlight    = 0U;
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
    NTSTATUS                 status;

    PAGED_CODE();

    if (eng->PoolAllocated == 0U) {
        return;
    }

    WDF_REQUEST_REUSE_PARAMS_INIT(&reuseParams, WDF_REQUEST_REUSE_NO_FLAGS, STATUS_SUCCESS);

    for (s = 0U; s < (uint32_t)eng->PoolOutSlots && s < NUDDC_OUT_URB_SLOTS; ++s) {
        PNUDDC_OUT_URB_SLOT slot = &hot->OutSlots[s];

        hot->ZcLine.ZcStartFrames[s] = ~0ULL;
        NuddcCleanupPartialMdls(slot, TRUE);

        if (slot->Request == NULL) {
            NuddcStreamFreePools(DevCtx);
            return;
        }
        status = WdfRequestReuse(slot->Request, &reuseParams);
        if (!NT_SUCCESS(status)) {
            NuddcStreamFreePools(DevCtx);
            return;
        }

        slot->SubmittedFrames    = 0U;
        slot->SubmittedPackets   = 0U;
        slot->UrbMsInFlight      = 0U;
        slot->InUse              = 0U;
        slot->UsedZeroCopy       = 0U;
        slot->UsedChainedMdl     = 0U;
        slot->UsedPreroll        = 0U;
        slot->UsedPostroll       = 0U;
        slot->PoolIdxInFlight    = 0U;
        slot->UsedExplicitFrame  = 0U;
    }

    for (s = 0U; s < NUDDC_FB_URB_SLOTS; ++s) {
        PNUDDC_FB_URB_SLOT slot = &hot->FbSlots[s];

        if (slot->Request == NULL) {
            NuddcStreamFreePools(DevCtx);
            return;
        }
        status = WdfRequestReuse(slot->Request, &reuseParams);
        if (!NT_SUCCESS(status)) {
            NuddcStreamFreePools(DevCtx);
            return;
        }

        slot->FbMsInFlight       = 0U;
        slot->SubmittedPackets   = 0U;
        slot->StartFrameInFlight = 0U;
        slot->InUse              = 0U;
        slot->UsedExplicitFrame  = 0U;
        slot->UsedSparse1Pkt     = 0U;
        slot->PoolIdxInFlight    = 0U;
    }
}

/*
 * Compute rate-adaptive and WaveRT-session-adaptive DMA pool geometry:
 *   - <= 192 kHz ASIO:    allows up to 16 ms (128-pkt) OUT URBs; outBufBytes <= 28 KB (<= 64 KB boundary)
 *   - 352.8 / 384 kHz:    <= 4 ms OUT (32-pkt), <= 4 slots, <= 16 ms FB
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
    uint32_t             maxUrbMs     = NUDDC_MAX_URB_MS; /* 16 ms for <= 192 kHz */
    uint32_t             maxSlots     = NUDDC_OUT_URB_SLOTS;
    uint32_t             maxFbMs      = 16U;
    uint32_t             fbStride     = eng->ActiveAltCap.FbMaxPacketSize;
    uint32_t             fbBytes;
    uint64_t             maxFramesByRate;
    uint64_t             maxFramesByHw;
    uint64_t             neededFrames;
    uint32_t             outBytes;

    PAGED_CODE();

    if (sampleRateHz == 0U) {
        sampleRateHz = 192000U; /* Conservative fallback */
    }
    if (outMaxPkt < NUDDC_FRAME_STRIDE_BYTES || outMaxPkt > 1024U) {
        outMaxPkt = 776U; /* Real HW default */
    }

    /* Rate-based hard ceilings matching NuddcTuningApplyClamp */
    if (sampleRateHz >= 705600U) {
        maxUrbMs = 1U;
        maxSlots = 4U;
        maxFbMs  = 4U;
    } else if (sampleRateHz >= 352800U) {
        maxUrbMs = 4U;
        maxSlots = 4U;
        maxFbMs  = 16U;
    }

    /* WaveRT session ceilings unified via NuddcCalcWasapiSafeUrbQueue (dual query) */
    if (ReadAcquire(&DevCtx->ActiveStreamOwner) == NUDDC_OWNER_WASAPI &&
        DevCtx->Ks.BufferFrames > 0U) {
        uint32_t notifCount    = DevCtx->Ks.NotificationCount;
        uint32_t periodFrames  = (notifCount >= 2U)
                               ? (DevCtx->Ks.BufferFrames / notifCount)
                               : (DevCtx->Ks.BufferFrames / 2U);
        uint32_t effPacketMode = (uint32_t)NuddcKsIsPacketModeLocked(DevCtx);
        uint32_t safeMaxUrbMs  = maxUrbMs;
        uint32_t safeMaxSlots  = maxSlots;
        uint32_t unusedQ       = 0U;
        uint32_t unusedU       = 0U;

        if (effPacketMode == 0U && notifCount >= 2U && periodFrames > 0U) {
            uint32_t periodMsRound = NuddcCalcWasapiPeriodMsRound(sampleRateHz, periodFrames);
            if (periodMsRound == 10U) {
                effPacketMode = 1U;
            }
        }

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
    maxFramesByRate = (((uint64_t)sampleRateHz * (uint64_t)maxUrbMs * 102ULL) / 100000ULL) + 16ULL;
    maxFramesByHw   = (uint64_t)(maxUrbMs * 8U) * (uint64_t)(outMaxPkt / NUDDC_FRAME_STRIDE_BYTES);
    neededFrames    = (maxFramesByRate < maxFramesByHw) ? maxFramesByRate : maxFramesByHw;
    outBytes        = (uint32_t)ROUND_TO_PAGES((SIZE_T)(neededFrames * (uint64_t)NUDDC_FRAME_STRIDE_BYTES));
    if (outBytes < PAGE_SIZE) {
        outBytes = PAGE_SIZE;
    }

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
    PHYSICAL_ADDRESS      lowAddr;
    PHYSICAL_ADDRESS      highAddr4GB;
    PHYSICAL_ADDRESS      highAddrAny;
    PHYSICAL_ADDRESS      outBoundary;
    PHYSICAL_ADDRESS      fbBoundary;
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

    /* Cache pipe handles & I/O targets once per pool init (eliminates hot-path fallback checks) */
    if (DevCtx->OutPipeHandle == NULL && DevCtx->OutIsochPipe != NULL) {
        DevCtx->OutPipeHandle = WdfUsbTargetPipeWdmGetPipeHandle(DevCtx->OutIsochPipe);
    }
    if (DevCtx->OutIoTarget == NULL && DevCtx->OutIsochPipe != NULL) {
        DevCtx->OutIoTarget = WdfUsbTargetPipeGetIoTarget(DevCtx->OutIsochPipe);
    }
    if (DevCtx->FbPipeHandle == NULL && DevCtx->FbIsochPipe != NULL) {
        DevCtx->FbPipeHandle = WdfUsbTargetPipeWdmGetPipeHandle(DevCtx->FbIsochPipe);
    }
    if (DevCtx->FbIoTarget == NULL && DevCtx->FbIsochPipe != NULL) {
        DevCtx->FbIoTarget = WdfUsbTargetPipeGetIoTarget(DevCtx->FbIsochPipe);
    }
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
            for (s = 0U; s < (uint32_t)outSlotCount; ++s) {
                PNUDDC_OUT_URB_SLOT slot = &hot->OutSlots[s];
                NuddcCleanupPartialMdls(slot, TRUE);
                if (slot->DmaBuf != NULL) {
                    RtlZeroMemory(slot->DmaBuf, outBufBytes);
                }
                slot->SubmittedFrames    = 0U;
                slot->SubmittedPackets   = 0U;
                slot->UrbMsInFlight      = 0U;
                slot->InUse              = 0U;
                slot->UsedZeroCopy       = 0U;
                slot->UsedChainedMdl     = 0U;
                slot->UsedPreroll        = 0U;
                slot->UsedPostroll       = 0U;
                slot->PoolIdxInFlight    = 0U;
                slot->UsedExplicitFrame  = 0U;

                for (v = 0U; v < (uint32_t)outVarCount; ++v) {
                    PURB u = slot->UrbPtr[v];
                    u->UrbHeader.Function                    = URB_FUNCTION_ISOCH_TRANSFER;
                    u->UrbHeader.Status                      = 0;
                    u->UrbIsochronousTransfer.PipeHandle     = outPipeHandle;
                    u->UrbIsochronousTransfer.TransferBuffer = NULL;
                    u->UrbIsochronousTransfer.UrbLink        = NULL;
                    u->UrbIsochronousTransfer.ErrorCount     = 0;
                }
            }

            RtlZeroMemory(eng->FbDmaPage, PAGE_SIZE);
            for (s = 0U; s < NUDDC_FB_URB_SLOTS; ++s) {
                PNUDDC_FB_URB_SLOT slot = &hot->FbSlots[s];
                slot->FbMsInFlight       = 0U;
                slot->SubmittedPackets   = 0U;
                slot->StartFrameInFlight = 0U;
                slot->InUse              = 0U;
                slot->UsedExplicitFrame  = 0U;
                slot->UsedSparse1Pkt     = 0U;
                slot->PoolIdxInFlight    = 0U;

                for (v = 0U; v < (uint32_t)fbVarCount; ++v) {
                    PURB  u     = slot->UrbPtr[v];
                    ULONG nPkts = kFbPacketsPerVariant[v];
                    ULONG pIdx;
                    u->UrbHeader.Function                           = URB_FUNCTION_ISOCH_TRANSFER;
                    u->UrbHeader.Status                             = 0;
                    u->UrbIsochronousTransfer.PipeHandle            = fbPipeHandle;
                    u->UrbIsochronousTransfer.TransferBufferLength  = nPkts * fbPktStride;
                    u->UrbIsochronousTransfer.TransferBuffer        = NULL;
                    u->UrbIsochronousTransfer.TransferBufferMDL     = slot->DmaMdl;
                    u->UrbIsochronousTransfer.UrbLink               = NULL;
                    u->UrbIsochronousTransfer.ErrorCount            = 0;
                    for (pIdx = 0UL; pIdx < nPkts; ++pIdx) {
                        u->UrbIsochronousTransfer.IsoPacket[pIdx].Offset = pIdx * fbPktStride;
                        u->UrbIsochronousTransfer.IsoPacket[pIdx].Length = 0;
                        u->UrbIsochronousTransfer.IsoPacket[pIdx].Status = 0;
                    }
                }
                {
                    PURB u = slot->SparseUrbPtr;
                    u->UrbHeader.Function                          = URB_FUNCTION_ISOCH_TRANSFER;
                    u->UrbHeader.Status                            = 0;
                    u->UrbIsochronousTransfer.PipeHandle           = fbPipeHandle;
                    u->UrbIsochronousTransfer.TransferBufferLength = fbPktStride;
                    u->UrbIsochronousTransfer.TransferBuffer       = NULL;
                    u->UrbIsochronousTransfer.TransferBufferMDL    = slot->DmaMdl;
                    u->UrbIsochronousTransfer.UrbLink              = NULL;
                    u->UrbIsochronousTransfer.ErrorCount           = 0;
                    u->UrbIsochronousTransfer.IsoPacket[0].Offset  = 0UL;
                    u->UrbIsochronousTransfer.IsoPacket[0].Length  = 0UL;
                    u->UrbIsochronousTransfer.IsoPacket[0].Status  = 0;
                }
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

    lowAddr.QuadPart     = 0LL;
    highAddr4GB.QuadPart = 0xFFFFFFFFLL; /* 32-bit xHCI < 4 GB physical preference */
    highAddrAny.QuadPart = -1LL;
    /* Keep <=64KB fallback DMA buffers strictly inside a single 64KB xHCI TRB boundary (0% splits) */
    outBoundary.QuadPart = (outBufBytes <= 0x10000U) ? 0x10000LL : 0LL;
    fbBoundary.QuadPart  = 0x10000LL;

    /* Clear all OUT slots and ZcStartFrames so unallocated upper slots remain clean */
    RtlZeroMemory(hot->OutSlots, sizeof(hot->OutSlots));
    for (s = 0U; s < NUDDC_OUT_URB_SLOTS; ++s) {
        hot->ZcLine.ZcStartFrames[s] = ~0ULL;
    }

    /* Allocate rate/session-adaptive OUT slots: <4GB contiguous DmaBuf + PartialMdl/2 + URBs */
    for (s = 0U; s < (uint32_t)outSlotCount; ++s) {
        PNUDDC_OUT_URB_SLOT slot = &hot->OutSlots[s];

        slot->DevCtx      = DevCtx;
        slot->SlotIndex   = s;
        slot->DmaBufBytes = outBufBytes;

        slot->DmaBuf = MmAllocateContiguousNodeMemory(
            outBufBytes,
            lowAddr,
            highAddr4GB,
            outBoundary,
            PAGE_READWRITE,
            MM_ANY_NODE_OK
        );
        if (slot->DmaBuf != NULL) {
            slot->DmaBufIsContiguous = 1U;
            slot->DmaBufIsBelow4GB   = 1U;
            RtlZeroMemory(slot->DmaBuf, outBufBytes);
        } else {
            allOutBelow4GB = 0U;
            slot->DmaBuf = MmAllocateContiguousNodeMemory(
                outBufBytes,
                lowAddr,
                highAddrAny,
                outBoundary,
                PAGE_READWRITE,
                MM_ANY_NODE_OK
            );
            if (slot->DmaBuf != NULL) {
                slot->DmaBufIsContiguous = 1U;
                slot->DmaBufIsBelow4GB   = 0U;
                RtlZeroMemory(slot->DmaBuf, outBufBytes);
            } else {
                slot->DmaBufIsContiguous = 0U;
                slot->DmaBufIsBelow4GB   = 0U;
                allOutContig             = 0U;
                slot->DmaBuf = ExAllocatePool2(POOL_FLAG_NON_PAGED, outBufBytes, NUDDC_POOL_TAG_DMA);
            }
        }
        if (slot->DmaBuf == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto Fail;
        }

        slot->DmaMdl = IoAllocateMdl(slot->DmaBuf, outBufBytes, FALSE, FALSE, NULL);
        if (slot->DmaMdl == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto Fail;
        }
        MmBuildMdlForNonPagedPool(slot->DmaMdl);

        /*
         * Pre-allocate both PartialMdl and PartialMdl2 sized for worst-case sub-page
         * alignment (PAGE_SIZE - 1) covering outBufBytes so IoBuildPartialMdl can NEVER
         * trigger Bug Check 0x40 (TARGET_MDL_TOO_SMALL) on direct or chained-MDL wraps.
         */
        slot->PartialMdl = IoAllocateMdl(
            (PVOID)(ULONG_PTR)(PAGE_SIZE - 1),
            outBufBytes,
            FALSE,
            FALSE,
            NULL
        );
        if (slot->PartialMdl == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto Fail;
        }

        slot->PartialMdl2 = IoAllocateMdl(
            (PVOID)(ULONG_PTR)(PAGE_SIZE - 1),
            outBufBytes,
            FALSE,
            FALSE,
            NULL
        );
        if (slot->PartialMdl2 == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto Fail;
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

        for (v = 0U; v < (uint32_t)outVarCount; ++v) {
            PURB  u;
            ULONG nPkts = kOutPacketsPerVariant[v];

            WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
            attrs.ParentObject = DevCtx->Device;
            status = WdfUsbTargetDeviceCreateIsochUrb(
                DevCtx->UsbDevice,
                &attrs,
                nPkts,
                &slot->UrbMem[v],
                &slot->UrbPtr[v]
            );
            if (!NT_SUCCESS(status) || slot->UrbPtr[v] == NULL) {
                status = NT_SUCCESS(status) ? STATUS_INSUFFICIENT_RESOURCES : status;
                goto Fail;
            }

            /* Pre-init invariant OUT URB fields once (preserving USBD hca) */
            u                                          = slot->UrbPtr[v];
            u->UrbHeader.Length                        = (USHORT)GET_ISO_URB_SIZE(nPkts);
            u->UrbHeader.Function                      = URB_FUNCTION_ISOCH_TRANSFER;
            u->UrbHeader.Status                        = 0;
            u->UrbIsochronousTransfer.PipeHandle       = outPipeHandle;
            u->UrbIsochronousTransfer.TransferBuffer   = NULL;
            u->UrbIsochronousTransfer.UrbLink          = NULL;
            u->UrbIsochronousTransfer.NumberOfPackets  = nPkts;
            u->UrbIsochronousTransfer.ErrorCount       = 0;
        }
    }

    /*
     * Allocate a single <4 GB-preferred 4 KB page shared by FbSlots[0..1].DmaBuf
     * (+0x00 and +0x40 on 4B stride; 64B-aligned, 0 page straddles, 0 false sharing).
     */
    eng->FbDmaPage = MmAllocateContiguousNodeMemory(
        PAGE_SIZE,
        lowAddr,
        highAddr4GB,
        fbBoundary,
        PAGE_READWRITE,
        MM_ANY_NODE_OK
    );
    if (eng->FbDmaPage != NULL) {
        fbContig   = 1U;
        fbBelow4GB = 1U;
        RtlZeroMemory(eng->FbDmaPage, PAGE_SIZE);
    } else {
        eng->FbDmaPage = MmAllocateContiguousNodeMemory(
            PAGE_SIZE,
            lowAddr,
            highAddrAny,
            fbBoundary,
            PAGE_READWRITE,
            MM_ANY_NODE_OK
        );
        if (eng->FbDmaPage != NULL) {
            fbContig   = 1U;
            fbBelow4GB = 0U;
            RtlZeroMemory(eng->FbDmaPage, PAGE_SIZE);
        } else {
            fbContig   = 0U;
            fbBelow4GB = 0U;
            eng->FbDmaPage = ExAllocatePool2(POOL_FLAG_NON_PAGED, PAGE_SIZE, NUDDC_POOL_TAG_DMA);
        }
    }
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

        RtlZeroMemory(slot, sizeof(*slot));
        slot->DevCtx            = DevCtx;
        slot->SlotIndex         = (uint8_t)s;
        slot->PacketStrideBytes = (uint16_t)fbPktStride;
        slot->DmaBufBytes       = (uint16_t)fbBufBytes;
        slot->DmaBuf            = ((uint8_t*)eng->FbDmaPage) + ((SIZE_T)s * fbSlotStride);

        slot->DmaMdl = IoAllocateMdl(slot->DmaBuf, fbBufBytes, FALSE, FALSE, NULL);
        if (slot->DmaMdl == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto Fail;
        }
        MmBuildMdlForNonPagedPool(slot->DmaMdl);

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

        for (v = 0U; v < (uint32_t)fbVarCount; ++v) {
            PURB  u;
            ULONG nPkts = kFbPacketsPerVariant[v];
            ULONG pIdx;

            WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
            attrs.ParentObject = DevCtx->Device;
            status = WdfUsbTargetDeviceCreateIsochUrb(
                DevCtx->UsbDevice,
                &attrs,
                nPkts,
                &slot->UrbMem[v],
                &slot->UrbPtr[v]
            );
            if (!NT_SUCCESS(status) || slot->UrbPtr[v] == NULL) {
                status = NT_SUCCESS(status) ? STATUS_INSUFFICIENT_RESOURCES : status;
                goto Fail;
            }

            /* Pre-init invariant FB URB fields & static IsoPacket[].Offset */
            u                                               = slot->UrbPtr[v];
            u->UrbHeader.Length                             = (USHORT)GET_ISO_URB_SIZE(nPkts);
            u->UrbHeader.Function                           = URB_FUNCTION_ISOCH_TRANSFER;
            u->UrbHeader.Status                             = 0;
            u->UrbIsochronousTransfer.PipeHandle            = fbPipeHandle;
            u->UrbIsochronousTransfer.TransferBufferLength  = nPkts * fbPktStride;
            u->UrbIsochronousTransfer.TransferBuffer        = NULL;
            u->UrbIsochronousTransfer.TransferBufferMDL     = slot->DmaMdl;
            u->UrbIsochronousTransfer.UrbLink               = NULL;
            u->UrbIsochronousTransfer.NumberOfPackets       = nPkts;
            u->UrbIsochronousTransfer.ErrorCount            = 0;
            for (pIdx = 0UL; pIdx < nPkts; ++pIdx) {
                u->UrbIsochronousTransfer.IsoPacket[pIdx].Offset = pIdx * fbPktStride;
                u->UrbIsochronousTransfer.IsoPacket[pIdx].Length = 0;
                u->UrbIsochronousTransfer.IsoPacket[pIdx].Status = 0;
            }
        }

        /* 1-packet Isoch URB for Sparse 16 ms Explicit-StartFrame FB IN */
        WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
        attrs.ParentObject = DevCtx->Device;
        status = WdfUsbTargetDeviceCreateIsochUrb(
            DevCtx->UsbDevice,
            &attrs,
            1UL,
            &slot->SparseUrbMem,
            &slot->SparseUrbPtr
        );
        if (!NT_SUCCESS(status) || slot->SparseUrbPtr == NULL) {
            status = NT_SUCCESS(status) ? STATUS_INSUFFICIENT_RESOURCES : status;
            goto Fail;
        }
        {
            PURB u = slot->SparseUrbPtr;
            u->UrbHeader.Length                            = (USHORT)GET_ISO_URB_SIZE(1UL);
            u->UrbHeader.Function                          = URB_FUNCTION_ISOCH_TRANSFER;
            u->UrbHeader.Status                            = 0;
            u->UrbIsochronousTransfer.PipeHandle           = fbPipeHandle;
            u->UrbIsochronousTransfer.TransferBufferLength = fbPktStride;
            u->UrbIsochronousTransfer.TransferBuffer       = NULL;
            u->UrbIsochronousTransfer.TransferBufferMDL    = slot->DmaMdl;
            u->UrbIsochronousTransfer.UrbLink              = NULL;
            u->UrbIsochronousTransfer.NumberOfPackets      = 1UL;
            u->UrbIsochronousTransfer.ErrorCount           = 0;
            u->UrbIsochronousTransfer.IsoPacket[0].Offset  = 0UL;
            u->UrbIsochronousTransfer.IsoPacket[0].Length  = 0UL;
            u->UrbIsochronousTransfer.IsoPacket[0].Status  = 0;
        }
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

static __declspec(noinline) BOOLEAN
NuddcRetryChainedOutFallback(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _Inout_ NUDDC_OUT_SUBMIT_PLAN* Plan
);

static __declspec(noinline) void
NuddcHandleOutDispatchFailCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ const NUDDC_OUT_SUBMIT_PLAN* Plan,
    _In_ BOOLEAN ChainedInvalid,
    _In_ LARGE_INTEGER QpcStart,
    _Inout_ PKEVENT* InOutAsioNotifyEvent,
    _Inout_ PBOOLEAN InOutWakeWaveRtAfterFail
);

static __declspec(noinline) void
NuddcRecordOutTelemFullCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ LARGE_INTEGER QpcStart
);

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
    uint64_t rSub  = Eng->SubmittedFrameIndex;
    uint64_t rWr   = (uint64_t)ReadAcquire64((volatile LONG64*)&Hdr->Producer.WriteFrameIndex);
    uint64_t rFill = (rWr >= rSub && (rWr - rSub) <= (uint64_t)Eng->ActiveRingCapFrames)
                   ? (rWr - rSub)
                   : 0ULL;

    while (urbMs > 1U) {
        uint32_t needFrames = (uint32_t)((Eng->Pacing.Rate32_32 * (uint64_t)(urbMs * 8U)) >> 32) + 8U;
        if (rFill >= (uint64_t)needFrames * 2ULL) {
            break;
        }
        urbMs >>= 1;
    }

    if (urbMs >= TargetUrbMs) {
        Eng->AsioUrbRampHoldCount = 0U;
        Eng->FbFrameSeeded        = 0U; /* Re-align Sparse FB once final TargetUrbMs is reached */
    } else {
        Eng->AsioUrbRampHoldCount--;
        *InOutUrbMs   = urbMs;
        *InOutPoolIdx = NuddcUrbMsToPoolIndex(urbMs);
    }
}

static __declspec(noinline) void
NuddcSyncAsioShmUrbMetaLockedCold(
    _In_ const NUDDC_STREAM_ENGINE* Eng,
    _In_ NUDDC_SHM_HEADER* Hdr,
    _In_ uint32_t TargetUrbMs
)
{
    if ((uint32_t)ReadNoFence((volatile LONG*)&Hdr->Consumer.ActiveUrbMs) != TargetUrbMs) {
        WriteNoFence((volatile LONG*)&Hdr->Consumer.ActiveUrbMs, (LONG)TargetUrbMs);
    }
    if ((uint32_t)ReadNoFence((volatile LONG*)&Hdr->Consumer.ActiveQueueCount) !=
        Eng->ActiveTuning.EffectiveQueueCount) {
        WriteNoFence((volatile LONG*)&Hdr->Consumer.ActiveQueueCount,
            (LONG)Eng->ActiveTuning.EffectiveQueueCount);
    }
    if ((uint32_t)ReadNoFence((volatile LONG*)&Hdr->Consumer.ActiveTuningGen) !=
        Eng->ActiveTuning.TuningGeneration) {
        WriteRelease((volatile LONG*)&Hdr->Consumer.ActiveTuningGen,
            (LONG)Eng->ActiveTuning.TuningGeneration);
    }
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
    _In_ PNUDDC_HOT_RUNTIME Hot,
    _In_ LONG Owner,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_ PNUDDC_OUT_URB_SLOT Slot,
    _In_ uint32_t TargetUrbMs,
    _In_ uint32_t TotalFrames,
    _Inout_ NUDDC_OUT_SUBMIT_PLAN* Plan
)
{
    PNUDDC_STREAM_ENGINE eng = &Hot->Engine;

    eng->PrerollFramesRemaining = (eng->PrerollFramesRemaining > TotalFrames)
                                ? (eng->PrerollFramesRemaining - TotalFrames)
                                : 0U;

    NuddcFillSilenceFrames(Slot->DmaBuf, TotalFrames, eng->SilenceWord);

    Slot->UsedZeroCopy                         = 0U;
    Slot->UsedChainedMdl                       = 0U;
    Slot->UsedPreroll                          = 1U;
    Slot->UsedPostroll                         = 0U;
    if (Owner == NUDDC_OWNER_ASIO) {
        Hot->ZcLine.ZcStartFrames[Slot->SlotIndex] = ~0ULL;
    }
    eng->LastOutEndedWithSilence               = 1U;

    Plan->IsPreroll = 1U;

    if (Owner == NUDDC_OWNER_ASIO && Hdr != NULL) {
        NuddcSyncAsioShmUrbMetaLockedCold(eng, Hdr, TargetUrbMs);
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
            RtlCopyMemory(dstPtr, srcPtr, (SIZE_T)chunk * NUDDC_FRAME_STRIDE_BYTES);
        } else {
            NuddcExpandPcmFramesToS32((int32_t*)dstPtr, srcPtr, chunk, SrcStrideBytes);
        }
        dstOff += chunk;
        rem    -= chunk;
        pos     = 0U;
    }
}

static __declspec(noinline) void
NuddcPrepareAsioCopyFallbackLockedCold(
    _In_ PNUDDC_HOT_RUNTIME Hot,
    _In_ NUDDC_SHM_HEADER* Hdr,
    _In_ PNUDDC_OUT_URB_SLOT Slot,
    _In_ const uint8_t* RingBase,
    _In_ uint64_t SubIdx,
    _In_ uint32_t StartPos,
    _In_ uint32_t CopyFrames,
    _In_ uint32_t TotalFrames,
    _In_ uint32_t ProdFlags
)
{
    PNUDDC_STREAM_ENGINE eng = &Hot->Engine;

    Slot->UsedZeroCopy                         = 0U;
    Slot->UsedChainedMdl                       = 0U;
    Slot->UsedPostroll                         = 0U;
    Hot->ZcLine.ZcStartFrames[Slot->SlotIndex] = ~0ULL;

    if ((ProdFlags & NUDDC_PROD_FLAG_MUTE_REQUEST) != 0U) {
        NuddcFillSilenceFrames(Slot->DmaBuf, TotalFrames, eng->SilenceWord);
        eng->LastOutEndedWithSilence = 1U;
    } else {
        if (CopyFrames > 0U) {
            NuddcCopyRingFramesToDmaCold(
                Slot->DmaBuf,
                RingBase,
                eng->ActiveRingCapFrames,
                StartPos,
                CopyFrames,
                NUDDC_FRAME_STRIDE_BYTES
            );
        }

        if (CopyFrames < TotalFrames) {
            NuddcFillSilenceFrames(
                ((uint8_t*)Slot->DmaBuf) + ((SIZE_T)CopyFrames * NUDDC_FRAME_STRIDE_BYTES),
                TotalFrames - CopyFrames,
                eng->SilenceWord
            );
            eng->RingUnderrunCount++;
            WriteNoFence((volatile LONG*)&Hdr->Consumer.XrunCount, (LONG)eng->RingUnderrunCount);
            eng->LastOutEndedWithSilence = 1U;
        } else {
            eng->LastOutEndedWithSilence = (TotalFrames > 0U) ? 0U : 1U;
        }
    }

    eng->SubmittedFrameIndex = SubIdx + (uint64_t)CopyFrames;
    eng->CopyFallbackUrbCount++;
}

static __declspec(noinline) void
NuddcPrepareWasapiCopyFallbackLockedCold(
    _In_ PNUDDC_HOT_RUNTIME Hot,
    _In_ PNUDDC_OUT_URB_SLOT Slot,
    _In_ const uint8_t* RingBase,
    _In_ uint32_t BufFrames,
    _In_ uint32_t StartPos,
    _In_ uint32_t CopyFrames,
    _In_ uint32_t TotalFrames,
    _In_ uint8_t EosRecvd,
    _In_ uint8_t FrameStrideBytes
)
{
    PNUDDC_STREAM_ENGINE eng = &Hot->Engine;

    Slot->UsedZeroCopy       = 0U;
    Slot->UsedChainedMdl     = 0U;
    Slot->UsedPostroll       = 0U;

    if (CopyFrames > 0U) {
        NuddcCopyRingFramesToDmaCold(
            Slot->DmaBuf,
            RingBase,
            BufFrames,
            StartPos,
            CopyFrames,
            FrameStrideBytes
        );
    }

    if (CopyFrames < TotalFrames) {
        NuddcFillSilenceFrames(
            ((uint8_t*)Slot->DmaBuf) + ((SIZE_T)CopyFrames * NUDDC_FRAME_STRIDE_BYTES),
            TotalFrames - CopyFrames,
            eng->SilenceWord
        );
        if (EosRecvd == 0U) {
            eng->RingUnderrunCount++;
        }
        eng->LastOutEndedWithSilence = 1U;
    } else {
        eng->LastOutEndedWithSilence = (TotalFrames > 0U) ? 0U : 1U;
    }

    eng->CopyFallbackUrbCount++;
}

/*
 * Prepare one graceful click-free stop post-roll URB into Slot->DmaBuf.
 * - PCM: ~2 ms 0-DIV pure-integer Q30 C1 cubic smoothstep fade from
 *        (PostrollLastL, PostrollLastR) to (0, 0) followed by pure 0x00000000
 *        silence for remaining 14-22 ms.
 * - DSD: pure 0x69696969 silence (never ramped).
 * - Never advances SubmittedFrameIndex, ReadFrameIndex, PresentedFrames, CompletedFrames,
 *   CopyFallbackUrbCount, or RingUnderrunCount, and never signals user events.
 */
static __declspec(noinline) BOOLEAN
NuddcPrepareOutPostrollLockedCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ PNUDDC_OUT_URB_SLOT Slot,
    _Out_ NUDDC_OUT_SUBMIT_PLAN* Plan
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    uint32_t             urbMs;
    uint32_t             poolIdx;
    uint32_t             numPackets;
    uint32_t             totalFrames;
    uint32_t             totalBytes;
    uint32_t             startFrame = 0U;
    ULONG                transferFlags;
    uint32_t             fadeRem;
    uint32_t             fadeStep;

    /* Explicit scalar init avoids transitive call memset (XMM0) */
    Plan->Slot          = Slot;
    Plan->UseZeroCopy   = 0U;
    Plan->UseChainedMdl = 0U;
    Plan->IsPreroll     = 0U;
    Plan->IsPostroll    = 0U;
    Plan->Valid         = 0U;

    if (DevCtx->OutIsochPipe == NULL || eng->PoolOutVariants == 0U || Slot->DmaBuf == NULL) {
        return FALSE;
    }

    urbMs   = eng->ActiveTuning.EffectiveUrbMs;
    poolIdx = NuddcUrbMsToPoolIndex(urbMs);
    if (poolIdx >= (uint32_t)eng->PoolOutVariants) {
        poolIdx = (uint32_t)eng->PoolOutVariants - 1U;
        urbMs   = 1U << poolIdx;
    }
    if (Slot->UrbMem[poolIdx] == NULL || Slot->UrbPtr[poolIdx] == NULL) {
        return FALSE;
    }

    numPackets  = kOutPacketsPerVariant[poolIdx];
    totalFrames = NuddcPacingFillIsochUrbPackets(
        &eng->Pacing,
        eng->ActiveTuning.PacingMode,
        numPackets,
        Slot->UrbPtr[poolIdx]->UrbIsochronousTransfer.IsoPacket
    );
    totalBytes = totalFrames * NUDDC_FRAME_STRIDE_BYTES;
    if (totalFrames == 0U || totalBytes > Slot->DmaBufBytes) {
        return FALSE;
    }

    if (eng->ActiveTuning.StartMode == NUDDC_START_EXPLICIT_FRAME &&
        eng->ExplicitFrameSeeded != 0U) {
        transferFlags           = USBD_TRANSFER_DIRECTION_OUT;
        startFrame              = eng->NextOutStartFrame;
        eng->NextOutStartFrame += urbMs;
        Slot->UsedExplicitFrame = 1U;
    } else {
        transferFlags           = USBD_TRANSFER_DIRECTION_OUT | USBD_START_ISO_TRANSFER_ASAP;
        startFrame              = 0U;
        Slot->UsedExplicitFrame = 0U;
    }

    fadeRem  = eng->PostrollFadeRemainingFrames;
    fadeStep = eng->PostrollFadeStepQ30;
    if (fadeRem > 0U && fadeStep > 0U &&
        eng->FormatTag != NUDDC_FMT_DSD_U32_BE &&
        eng->FormatTag != NUDDC_FMT_DSD_U32_LE) {
        uint32_t rampCount = (fadeRem < totalFrames) ? fadeRem : totalFrames;
        int32_t* dst       = (int32_t*)Slot->DmaBuf;
        int32_t  l0        = eng->PostrollLastL;
        int32_t  r0        = eng->PostrollLastR;
        uint32_t uQ30      = eng->PostrollFadeUQ30;
        uint32_t f;

        for (f = rampCount; f > 0U; --f) {
            uint32_t gainQ30;
            uQ30    += fadeStep;
            gainQ30  = NuddcSmoothstepFadeDownQ30(uQ30);
            dst[0]   = NuddcScaleS32ByQ30(l0, gainQ30);
            dst[1]   = NuddcScaleS32ByQ30(r0, gainQ30);
            dst     += 2;
        }
        eng->PostrollFadeUQ30            = uQ30;
        eng->PostrollFadeRemainingFrames = fadeRem - rampCount;

        if (rampCount < totalFrames) {
            NuddcFillSilenceFrames(
                ((uint8_t*)Slot->DmaBuf) + ((SIZE_T)rampCount * NUDDC_FRAME_STRIDE_BYTES),
                totalFrames - rampCount,
                eng->SilenceWord
            );
        }
    } else {
        NuddcFillSilenceFrames(Slot->DmaBuf, totalFrames, eng->SilenceWord);
    }

    Slot->UsedZeroCopy       = 0U;
    Slot->UsedChainedMdl     = 0U;
    Slot->UsedPreroll        = 0U;
    Slot->UsedPostroll       = 1U;
    if (ReadAcquire(&DevCtx->ActiveStreamOwner) == NUDDC_OWNER_ASIO) {
        hot->ZcLine.ZcStartFrames[Slot->SlotIndex] = ~0ULL;
    }

    Plan->UrbMs         = urbMs;
    Plan->NumPackets    = numPackets;
    Plan->PoolIdx       = poolIdx;
    Plan->TotalFrames   = totalFrames;
    Plan->TotalBytes    = totalBytes;
    Plan->StartFrame    = startFrame;
    Plan->TransferFlags = transferFlags;
    Plan->IsPostroll    = 1U;
    Plan->Valid         = 1U;
    return TRUE;
}

/*
 * Outlined contiguous multi-packet FB deduplication loop (keeps Sparse 1-pkt
 * hot completion free of loop bounds Spectre lfence barriers).
 */
static __declspec(noinline) void
NuddcProcessContiguousFbLockedCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_ PNUDDC_FB_URB_SLOT Slot,
    _In_ PURB Urb,
    _In_ uint32_t EffK,
    _In_ uint32_t FilterMode,
    _In_ BOOLEAN TelemFull
)
{
    PNUDDC_STREAM_ENGINE eng        = &DevCtx->Hot->Engine;
    uint32_t             numPackets = Slot->SubmittedPackets;
    uint32_t             i;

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
                NuddcCommitFeedbackSampleLocked(DevCtx, Hdr, fb16_16, EffK, FilterMode, TelemFull);
            } else {
                NuddcPacingOnContiguousEmptyWindow(&eng->Pacing, &eng->FbContigConsecEmptyWin);
            }
        }
    }
}

/*
 * Outlined cold fallback for non-zero Sparse 1-pkt IsoPacket[0].Offset
 * (or out-of-bounds offset), keeping hot NuddcFbUrbCompletion free of Spectre lfence.
 */
static __declspec(noinline) void
NuddcHandleSparseFbOffsetCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_ PNUDDC_FB_URB_SLOT Slot,
    _In_ ULONG PktOff,
    _In_ uint32_t EffK,
    _In_ uint32_t FilterMode,
    _In_ BOOLEAN TelemFull
)
{
    PNUDDC_STREAM_ENGINE eng = &DevCtx->Hot->Engine;

    if (PktOff <= Slot->DmaBufBytes &&
        (Slot->DmaBufBytes - PktOff) >= 4UL) {
        uint32_t rawFb;
        RtlCopyMemory(&rawFb, ((const uint8_t*)Slot->DmaBuf) + PktOff, sizeof(rawFb));
        eng->FbSparseConsecZeroLen = 0U;
        NuddcCommitFeedbackSampleLocked(DevCtx, Hdr, rawFb, EffK, FilterMode, TelemFull);
    } else {
        eng->Pacing.FeedbackInvalidCount++;
    }
}

/* =========================================================================
 * Isoch OUT URB Preparation (Inside SpinLock) & Dispatch (Outside SpinLock)
 * Compact /O1 I-cache packing for branch-heavy DPC glue (inner 128-pkt Delta-Sigma
 * loop in NuddcPacingFillIsochUrbPackets remains strictly /Ot MaxSpeed).
 * ========================================================================= */

/*
 * Prepare one Isoch OUT submission while caller ALREADY holds Hot->LockLine.SpinLock.
 * - Zero steady-state QueryBusTime calls (uses CurBusFrame only when ExplicitFrameSeeded == 0).
 * - Rate-change-only digital-zero pre-roll (PrerollFramesRemaining > 0) sends silent DmaBuf
 *   URBs without advancing stream cursors or CopyFallbackUrbCount.
 * - True Zero-Copy Partial-MDL (direct) + Chained Partial-MDL wraparound.
 * - WASAPI reads lock-free ProdLine.WriteStatePacked (zero SpinLock contention with audio thread).
 */
/* Outlined cold helper: seed Explicit OUT StartFrame clearing any in-flight ASAP slots */
static __declspec(noinline) void
NuddcSeedExplicitOutFrameLockedCold(
    _In_ PNUDDC_HOT_RUNTIME Hot,
    _In_ PNUDDC_OUT_URB_SLOT Slot,
    _In_ ULONG CurBusFrame
)
{
    PNUDDC_STREAM_ENGINE eng           = &Hot->Engine;
    uint32_t             asapClearance = 0U;
    uint32_t             sIdx;
    uint32_t             minStart;

    for (sIdx = 0U; sIdx < NUDDC_OUT_URB_SLOTS; ++sIdx) {
        const NUDDC_OUT_URB_SLOT* other = &Hot->OutSlots[sIdx];
        if (other != Slot && other->InUse != 0U && other->UsedExplicitFrame == 0U) {
            asapClearance += other->UrbMsInFlight;
        }
    }

    {
        uint32_t leadMargin = eng->ActiveTuning.StartMarginFrames;
        /* Progressively widen lead margin on repeated BAD_START_FRAME (USB4/hub IST) */
        if (eng->ConsecutiveBadStartFrames > 0U) {
            uint32_t extra = eng->ConsecutiveBadStartFrames * 2U;
            if (extra > 16U) {
                extra = 16U;
            }
            leadMargin += extra;
        }
        minStart = CurBusFrame + leadMargin +
                   asapClearance + ((asapClearance > 0U) ? 2U : 0U);
    }
    if (eng->OutFrameEverSeeded != 0U) {
        int32_t ahead = (int32_t)(eng->NextOutStartFrame - minStart);
        if (ahead <= 0 || ahead > 256) {
            eng->NextOutStartFrame = minStart;
        }
    } else {
        eng->NextOutStartFrame = minStart;
    }
    eng->ExplicitFrameSeeded = 1U;
    eng->OutFrameEverSeeded  = 1U;
}

/* Shared ASIO/WASAPI Direct Zero-Copy + Chained Partial-MDL plan builder under SpinLock */
static __declspec(noinline) BOOLEAN
NuddcTrySetupZeroCopyOutLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ LONG Owner,
    _In_ PNUDDC_OUT_URB_SLOT Slot,
    _In_opt_ PMDL SourceDmaMdl,
    _In_ uint8_t* RingBase,
    _In_ uint64_t SubIdx,
    _In_ uint32_t StartPos,
    _In_ uint32_t RingCap,
    _In_ uint32_t CopyFrames,
    _In_ uint32_t TotalFrames,
    _In_ BOOLEAN AllowZeroCopy,
    _Inout_ NUDDC_OUT_SUBMIT_PLAN* Plan
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;

    if (!AllowZeroCopy ||
        eng->ActiveTuning.ZeroCopyMode == 0U ||
        SourceDmaMdl == NULL ||
        Slot->PartialMdl == NULL ||
        CopyFrames != TotalFrames ||
        TotalFrames == 0U) {
        return FALSE;
    }

    if ((StartPos + TotalFrames) <= RingCap) {
        Slot->UsedZeroCopy       = 1U;
        Slot->UsedChainedMdl     = 0U;
        if (Owner == NUDDC_OWNER_ASIO) {
            hot->ZcLine.ZcStartFrames[Slot->SlotIndex] = SubIdx;
            eng->SubmittedFrameIndex = SubIdx + (uint64_t)TotalFrames;
        }

        Plan->UseZeroCopy        = 1U;
        Plan->ShmDmaMdl          = SourceDmaMdl;
        Plan->ZeroCopyByteOffset = StartPos * NUDDC_FRAME_STRIDE_BYTES;
        Plan->ZeroCopyVa         = RingBase + ((SIZE_T)StartPos * NUDDC_FRAME_STRIDE_BYTES);

        eng->LastOutEndedWithSilence = 0U;
        eng->ZeroCopyUrbCount++;
        return TRUE;
    }

    {
        uint32_t firstFrames  = RingCap - StartPos;
        uint32_t secondFrames = (TotalFrames > firstFrames) ? (TotalFrames - firstFrames) : 0U;
        uint32_t firstBytes   = firstFrames  * NUDDC_FRAME_STRIDE_BYTES;
        uint32_t secondBytes  = secondFrames * NUDDC_FRAME_STRIDE_BYTES;

        if (DevCtx->ChainedMdlsSupported &&
            ((eng->ActiveTuning.ExtFlags & NUDDC_EXT_REQ_CHAINED_MDL) != 0U) &&
            (eng->ChainedMdlFallbackLatched == 0U) &&
            (Slot->PartialMdl2 != NULL) &&
            (TotalFrames <= RingCap) &&
            (firstBytes > 0U) &&
            (secondBytes > 0U)) {
            Slot->UsedZeroCopy       = 1U;
            Slot->UsedChainedMdl     = 1U;
            if (Owner == NUDDC_OWNER_ASIO) {
                hot->ZcLine.ZcStartFrames[Slot->SlotIndex] = SubIdx;
                eng->SubmittedFrameIndex = SubIdx + (uint64_t)TotalFrames;
            }

            Plan->UseZeroCopy        = 1U;
            Plan->UseChainedMdl      = 1U;
            Plan->ShmDmaMdl          = SourceDmaMdl;
            Plan->ZeroCopyByteOffset = StartPos * NUDDC_FRAME_STRIDE_BYTES;
            Plan->ZeroCopyVa         = RingBase + ((SIZE_T)StartPos * NUDDC_FRAME_STRIDE_BYTES);
            Plan->ZeroCopyVa2        = RingBase;
            Plan->FirstBytes         = firstBytes;
            Plan->SecondBytes        = secondBytes;

            eng->LastOutEndedWithSilence = 0U;
            eng->ZeroCopyUrbCount++;
            return TRUE;
        }
    }

    return FALSE;
}

static BOOLEAN
NuddcPrepareOutSlotLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ LONG Owner,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_ PNUDDC_OUT_URB_SLOT Slot,
    _In_ BOOLEAN ForceAsap,
    _In_ BOOLEAN HasCurBusFrame,
    _In_ ULONG CurBusFrame,
    _Out_ NUDDC_OUT_SUBMIT_PLAN* Plan,
    _Inout_ PBOOLEAN ShouldSignal
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    uint32_t             targetUrbMs;
    uint32_t             urbMs;
    uint32_t             numPackets;
    uint32_t             poolIdx;
    uint32_t             totalFrames;
    uint32_t             totalBytes;
    uint32_t             startFrame = 0U;
    ULONG                transferFlags;
    uint64_t             subIdx;
    uint64_t             writeIdx;
    uint32_t             prodFlags;
    uint64_t             avail;
    uint32_t             copyFrames;
    uint32_t             startPos;
    uint64_t             writeIdxAfter;
    uint32_t             prodFlagsAfter;
    uint32_t             ringFill;
    uint32_t             lowWaterMark;

    /* Explicit scalar init avoids transitive call memset (XMM0) in Hot-6 DPC */
    Plan->Slot          = Slot;
    Plan->UseZeroCopy   = 0U;
    Plan->UseChainedMdl = 0U;
    Plan->IsPreroll     = 0U;
    Plan->IsPostroll    = 0U;
    Plan->Valid         = 0U;

    if (DevCtx->OutIsochPipe == NULL || eng->PoolOutVariants == 0U) {
        return FALSE;
    }

    if (Owner == NUDDC_OWNER_ASIO) {
        if (Hdr == NULL) {
            return FALSE;
        }
    } else if (Owner == NUDDC_OWNER_WASAPI) {
        if (DevCtx->Ks.BufferAttached == 0U ||
            DevCtx->Ks.WaveRtKernelVa == NULL ||
            DevCtx->Ks.BufferFrames == 0U) {
            return FALSE;
        }
    } else {
        return FALSE;
    }

    targetUrbMs = eng->ActiveTuning.EffectiveUrbMs;
    poolIdx     = NuddcUrbMsToPoolIndex(targetUrbMs);
    if (poolIdx >= (uint32_t)eng->PoolOutVariants) {
        poolIdx     = (uint32_t)eng->PoolOutVariants - 1U;
        targetUrbMs = 1U << poolIdx;
    }
    urbMs = targetUrbMs;

    /* Smooth live URB-growth ramp for ASIO (outlined cold helper) */
    if (Owner == NUDDC_OWNER_ASIO &&
        eng->PrerollFramesRemaining == 0U &&
        eng->AsioUrbRampHoldCount > 0U &&
        Hdr != NULL) {
        NuddcApplyAsioUrbRampLockedCold(eng, Hdr, targetUrbMs, &urbMs, &poolIdx);
    }

    if (Slot->UrbMem[poolIdx] == NULL || Slot->UrbPtr[poolIdx] == NULL) {
        return FALSE;
    }
    numPackets = kOutPacketsPerVariant[poolIdx];

    totalFrames = NuddcPacingFillIsochUrbPackets(
        &eng->Pacing,
        eng->ActiveTuning.PacingMode,
        numPackets,
        Slot->UrbPtr[poolIdx]->UrbIsochronousTransfer.IsoPacket
    );

    {
        uint32_t maxFrames = (Owner == NUDDC_OWNER_ASIO) ? eng->ActiveRingCapFrames : 0xFFFFFFFFU;
        uint32_t validMask = NuddcOutBoundsSpectreMask64(totalFrames, Slot->DmaBufBytes, maxFrames);
        totalFrames &= validMask;
        if (validMask == 0U) {
            return FALSE;
        }
        totalBytes = totalFrames * NUDDC_FRAME_STRIDE_BYTES;
    }

    /* Frame scheduling: Explicit StartFrame (zero steady-state MMIO, anti-rewind) vs ASAP */
    if (eng->ActiveTuning.StartMode == NUDDC_START_ASAP || ForceAsap) {
        transferFlags            = USBD_TRANSFER_DIRECTION_OUT | USBD_START_ISO_TRANSFER_ASAP;
        startFrame               = 0U;
        eng->ExplicitFrameSeeded = 0U;
        eng->OutFrameEverSeeded  = 0U;
    } else {
        if (eng->ExplicitFrameSeeded == 0U && HasCurBusFrame) {
            NuddcSeedExplicitOutFrameLockedCold(hot, Slot, CurBusFrame);
        }

        if (eng->ExplicitFrameSeeded != 0U) {
            transferFlags          = USBD_TRANSFER_DIRECTION_OUT;
            startFrame             = eng->NextOutStartFrame;
            eng->NextOutStartFrame += urbMs; /* StartFrame is in 1 ms frames */
        } else {
            transferFlags = USBD_TRANSFER_DIRECTION_OUT | USBD_START_ISO_TRANSFER_ASAP;
            startFrame    = 0U;
        }
    }
    Slot->UsedExplicitFrame = ((transferFlags & USBD_START_ISO_TRANSFER_ASAP) != 0UL) ? 0U : 1U;

    /* If a packet-based WaveRT client sends SetWritePacket after KSSTATE_RUN while
     * preroll is still active, cancel remaining preroll immediately to avoid notification stall. */
    if (Owner == NUDDC_OWNER_WASAPI &&
        eng->PrerollFramesRemaining > 0U &&
        NuddcKsIsPacketModeLocked(DevCtx) != 0U) {
        eng->PrerollFramesRemaining = 0U;
    }

    /* Rate-Change-Only Digital-Zero Pre-Roll (outlined cold helper) */
    if (eng->PrerollFramesRemaining > 0U) {
        NuddcPrepareOutPrerollLockedCold(hot, Owner, Hdr, Slot, targetUrbMs, totalFrames, Plan);
    } else if (Owner == NUDDC_OWNER_ASIO) {
        /* Consume ASIO SPSC ring slice from SubmittedFrameIndex */
        uint8_t* ringBase = NUDDC_SHM_RING_BYTES(Hdr);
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

        if (!NuddcTrySetupZeroCopyOutLocked(
                DevCtx,
                Owner,
                Slot,
                DevCtx->Shm.ShmDmaMdl,
                ringBase,
                subIdx,
                startPos,
                ringCap,
                copyFrames,
                totalFrames,
                ((prodFlags & NUDDC_PROD_FLAG_MUTE_REQUEST) == 0U) ? TRUE : FALSE,
                Plan)) {
            NuddcPrepareAsioCopyFallbackLockedCold(
                hot,
                Hdr,
                Slot,
                ringBase,
                subIdx,
                startPos,
                copyFrames,
                totalFrames,
                prodFlags
            );
        }

        /* Publish SubmittedFrameIndex and advance DMA-safe ReadFrameIndex once per submission */
        WriteRelease64((volatile LONG64*)&Hdr->Consumer.SubmittedFrameIndex, (LONG64)eng->SubmittedFrameIndex);
        NuddcUpdateSafeReadLocked(hot, Hdr);

        if ((uint32_t)ReadNoFence((volatile LONG*)&Hdr->Consumer.ActiveUrbMs) != targetUrbMs ||
            (uint32_t)ReadNoFence((volatile LONG*)&Hdr->Consumer.ActiveQueueCount) != eng->ActiveTuning.EffectiveQueueCount ||
            (uint32_t)ReadNoFence((volatile LONG*)&Hdr->Consumer.ActiveTuningGen) != eng->ActiveTuning.TuningGeneration) {
            NuddcSyncAsioShmUrbMetaLockedCold(eng, Hdr, targetUrbMs);
        }

        /*
         * Dekker wakeup protocol:
         * Full memory barrier ensures Consumer.SubmittedFrameIndex / ReadFrameIndex stores
         * are globally visible BEFORE inspecting Producer.ProducerFlags (NUDDC_PROD_FLAG_WAITING).
         */
        KeMemoryBarrier();

        prodFlagsAfter = (uint32_t)ReadAcquire((volatile LONG*)&Hdr->Producer.ProducerFlags);

        if ((prodFlagsAfter & NUDDC_PROD_FLAG_WAITING) != 0U ||
            eng->EffectiveTelemFull != 0U) {
            writeIdxAfter = (uint64_t)ReadAcquire64((volatile LONG64*)&Hdr->Producer.WriteFrameIndex);
            ringFill = (writeIdxAfter >= eng->SubmittedFrameIndex &&
                        (writeIdxAfter - eng->SubmittedFrameIndex) <= (uint64_t)ringCap)
                     ? (uint32_t)(writeIdxAfter - eng->SubmittedFrameIndex)
                     : 0U;
            if (eng->EffectiveTelemFull != 0U) {
                WriteNoFence((volatile LONG*)&Hdr->LiveTelem.RingFillFrames, (LONG)ringFill);
            }
        } else {
            writeIdxAfter = 0ULL;
            ringFill      = 0U;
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
                DevCtx->Shm.NotifyEvent != NULL &&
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
        PNUDDC_KS_STATE ks        = &DevCtx->Ks;
        uint32_t        bufFrames = ks->BufferFrames;
        uint8_t*        ringBase  = (uint8_t*)ks->WaveRtKernelVa;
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

        if (!NuddcTrySetupZeroCopyOutLocked(
                DevCtx,
                Owner,
                Slot,
                ks->WaveRtDmaMdl,
                ringBase,
                subIdx,
                startPos,
                bufFrames,
                copyFrames,
                totalFrames,
                (ks->FrameStrideBytes == NUDDC_FRAME_STRIDE_BYTES) ? TRUE : FALSE,
                Plan)) {
            NuddcPrepareWasapiCopyFallbackLockedCold(
                hot,
                Slot,
                ringBase,
                bufFrames,
                startPos,
                copyFrames,
                totalFrames,
                eosRecvd,
                ks->FrameStrideBytes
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

    Plan->UrbMs         = urbMs;
    Plan->NumPackets    = numPackets;
    Plan->PoolIdx       = poolIdx;
    Plan->TotalFrames   = totalFrames;
    Plan->TotalBytes    = totalBytes;
    Plan->StartFrame    = startFrame;
    Plan->TransferFlags = transferFlags;
    Plan->Valid         = 1U;
    return TRUE;
}

/*
 * Build PartialMdl (direct or chained), populate URB, reuse/format Request, and send
 * OUTSIDE SpinLock. Cleans up PartialMdl (unlinking Next=NULL FIRST) & PartialMdl2 on
 * every failure path so caller only needs to retire slot & advance SafeReadFrameIndex.
 */
static BOOLEAN
NuddcDispatchPreparedOutSlot(
    _In_ const NUDDC_OUT_SUBMIT_PLAN* Plan,
    _Out_opt_ PBOOLEAN OutChainedInvalidParam,
    _In_ uint8_t ParentSyncDepth
)
{
    PNUDDC_OUT_URB_SLOT      slot         = Plan->Slot;
    PNUDDC_DEVICE_CONTEXT    devCtx       = slot->DevCtx;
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

    if (OutChainedInvalidParam != NULL) {
        *OutChainedInvalidParam = FALSE;
    }

    if (Plan->Valid == 0U || devCtx->OutIsochPipe == NULL) {
        return FALSE;
    }

    urb      = slot->UrbPtr[Plan->PoolIdx];
    ioTarget = devCtx->OutIoTarget;
    if (urb == NULL || ioTarget == NULL) {
        return FALSE;
    }

    if (Plan->UseZeroCopy != 0U) {
        PUCHAR mdlBaseVa;
        if (Plan->ShmDmaMdl == NULL) {
            return FALSE;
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

    slot->SubmittedFrames  = Plan->TotalFrames;
    slot->SubmittedPackets = numPackets;
    slot->UrbMsInFlight    = Plan->UrbMs;
    slot->PoolIdxInFlight  = (uint8_t)Plan->PoolIdx;
    slot->UsedPreroll      = Plan->IsPreroll;
    slot->UsedPostroll     = Plan->IsPostroll;

    NuddcInitRequestReuseParamsNoXmm(&reuseParams);
    status = WdfRequestReuse(slot->Request, &reuseParams);
    if (!NT_SUCCESS(status)) {
        if (partialBuilt) {
            NuddcCleanupPartialMdls(slot, chainedBuilt);
        }
        return FALSE;
    }

    status = WdfUsbTargetPipeFormatRequestForUrb(
        devCtx->OutIsochPipe,
        slot->Request,
        slot->UrbMem[Plan->PoolIdx],
        NULL
    );
    if (!NT_SUCCESS(status)) {
        if (chainedBuilt && OutChainedInvalidParam != NULL &&
            NuddcIsChainedMdlRejectStatus(status, USBD_STATUS_SUCCESS)) {
            *OutChainedInvalidParam = TRUE;
        }
        if (partialBuilt) {
            NuddcCleanupPartialMdls(slot, chainedBuilt);
        }
        return FALSE;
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

    if (!sent) {
        if (chainedBuilt && OutChainedInvalidParam != NULL) {
            NTSTATUS reqStatus = WdfRequestGetStatus(slot->Request);
            if (NuddcIsChainedMdlRejectStatus(reqStatus, urb->UrbHeader.Status)) {
                *OutChainedInvalidParam = TRUE;
            }
        }
        if (partialBuilt) {
            /* Completion routine will NOT run when WdfRequestSend returns FALSE */
            NuddcCleanupPartialMdls(slot, chainedBuilt);
        }
    }
    return sent;
}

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
            if (xferBytes > slot->DmaBufBytes) {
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

/*
 * Outlined cold fault handler for Feedback IN loss (fatal I/O, low stack, or
 * both FB slots retired while RUNNING). Prevents silent open-loop clock drift
 * while keeping hot NuddcFbUrbCompletion compact.
 */
static __declspec(noinline) void
NuddcFailStreamOnFbLossLockedCold(
    _In_     PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_opt_ NUDDC_SHM_HEADER*     Hdr,
    _Inout_  LONG*                 InOutStreamState,
    _Inout_  PBOOLEAN              InOutWakeUserOnErr,
    _Inout_  PKEVENT*              InOutAsioErrEvent,
    _Inout_  LONG*                 InOutOwnerOnErr
)
{
    PNUDDC_STREAM_ENGINE eng = &DevCtx->Hot->Engine;

    NuddcPacingClearCrystalLock(&eng->Pacing);
    if (*InOutStreamState == NUDDC_STATE_RUNNING) {
        WriteRelease(&DevCtx->StreamState, NUDDC_STATE_ERROR);
        *InOutStreamState = NUDDC_STATE_ERROR;
        if (Hdr != NULL) {
            WriteRelease((volatile LONG*)&Hdr->Consumer.StreamState, NUDDC_STATE_ERROR);
        }
        *InOutOwnerOnErr = ReadAcquire(&DevCtx->ActiveStreamOwner);
        if (*InOutOwnerOnErr == NUDDC_OWNER_WASAPI) {
            NuddcKsPublishPosSnapLocked(DevCtx, FALSE);
        } else if (*InOutOwnerOnErr == NUDDC_OWNER_ASIO &&
                   *InOutAsioErrEvent == NULL &&
                   DevCtx->Shm.NotifyEvent != NULL) {
            /* Safe without ObRef: NuddcFbUrbCompletion holds +1 TotalActiveUrbCount execution pin
             * past KeSetEvent, and NuddcEvtFileCleanup drains AllUrbsDrainedEvent before ObDeref. */
            *InOutAsioErrEvent = DevCtx->Shm.NotifyEvent;
        }
        *InOutWakeUserOnErr = TRUE;
    }
}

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
    BOOLEAN               isFatalIo      = (!NT_SUCCESS(ioStatus) && NuddcIsFatalUsbIoStatus(ioStatus)) ? TRUE : FALSE;
    ULONG_PTR             curSp          = (ULONG_PTR)&ioStatus;
    uint8_t               syncDepth      = 0U;
    BOOLEAN               lowStack       = FALSE;
    BOOLEAN               wasSparse      = (slot->UsedSparse1Pkt != 0U) ? TRUE : FALSE;
    PURB                  urb            = wasSparse ? slot->SparseUrbPtr : slot->UrbPtr[slot->PoolIdxInFlight];
    USBD_STATUS           urbStatus      = (urb != NULL) ? urb->UrbHeader.Status : USBD_STATUS_SUCCESS;
    BOOLEAN               isBadStart     = (urbStatus == USBD_STATUS_BAD_START_FRAME) ? TRUE : FALSE;
    NUDDC_SHM_HEADER*     hdr            = NULL;
    NUDDC_FB_SUBMIT_PLAN  fbPlan;
    LONG                  streamState;
    BOOLEAN               forceAsap      = FALSE;
    BOOLEAN               shouldResubmit = FALSE;
    BOOLEAN               wakeUserOnErr  = FALSE;
    PKEVENT               asioErrEvent   = NULL;
    LONG                  ownerOnErr     = NUDDC_OWNER_NONE;
    uint32_t              refsToRelease  = 1U; /* Dedicated +1 completion execution pin */
    BOOLEAN               atDpc;
    KIRQL                 oldIrql;

    UNREFERENCED_PARAMETER(Request);
    UNREFERENCED_PARAMETER(Target);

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
    atDpc       = NuddcAcquireEngineLock(&hot->LockLine.SpinLock, &oldIrql);
    hdr         = NuddcGetActiveAsioHdrLocked(devCtx);
    streamState = ReadAcquire(&devCtx->StreamState);

    if (streamState == NUDDC_STATE_STOPPING) {
        /* Intentional stop-drain completion/cancellation: never inflate FeedbackInvalidCount or latch off sparse FB */
    } else if (NT_SUCCESS(ioStatus) && !isBadStart && USBD_SUCCESS(urbStatus)) {
        BOOLEAN telemFull = (eng->EffectiveTelemFull != 0U) ? TRUE : FALSE;

        eng->ConsecutiveFbErrors = 0U;
        if (streamState == NUDDC_STATE_RUNNING && urb != NULL) {
            uint32_t filterMode = eng->ActiveTuning.FeedbackFilterMode;
            uint32_t effK       = eng->ActiveTuning.EffectiveIirShiftK;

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
                    if (pktOff == 0UL && slot->DmaBufBytes >= 4U) {
                        /* Direct 4B LE load at 64B-aligned base (0 Spectre lfence in steady state) */
                        uint32_t rawFb = *(const uint32_t*)slot->DmaBuf;
                        eng->FbSparseConsecZeroLen = 0U;
                        NuddcCommitFeedbackSampleLocked(devCtx, hdr, rawFb, effK, filterMode, telemFull);
                    } else {
                        NuddcHandleSparseFbOffsetCold(devCtx, hdr, slot, pktOff, effK, filterMode, telemFull);
                    }
                } else if (pktLen == 0UL) {
                    /*
                     * Single pktLen==0 Sparse FB phase hop away from XMOS sofCount==128 edge.
                     * Hop +stepMs if EffectiveUrbMs <= 8 (preserving OUT_end+1 alignment), else +1
                     * (at 16 ms URB, +1 avoids splitting 62.5 Hz OUT+FB into permanent 125 Hz wakes).
                     * Guarded by mod-16 phase match so the pre-hop in-flight peer slot never
                     * double-hops; 4-miss fallback remains safety net.
                     */
                    eng->FbSparseConsecZeroLen++;
                    if (eng->FbSparseConsecZeroLen >= NUDDC_FB_SPARSE_MAX_ZERO_LEN) {
                        NuddcLatchOffSparseFbLocked(eng, TRUE);
                    } else if (eng->FbFrameSeeded != 0U &&
                               ((eng->NextFbStartFrame - slot->StartFrameInFlight) & 15U) == 0U) {
                        uint32_t stepMs = eng->ActiveTuning.EffectiveUrbMs;
                        uint32_t hopMs  = (stepMs > 0U && stepMs <= 8U) ? stepMs : 1U;
                        eng->NextFbStartFrame += hopMs;
                    }
                } else {
                    eng->Pacing.FeedbackInvalidCount++;
                }
            } else {
                /* Contiguous multi-pkt 16 ms deduplication outlined into cold helper */
                NuddcProcessContiguousFbLockedCold(devCtx, hdr, slot, urb, effK, filterMode, telemFull);
            }
        }
    } else if (streamState != NUDDC_STATE_RUNNING &&
               (ioStatus == STATUS_CANCELLED || urbStatus == USBD_STATUS_CANCELED)) {
        /* Intentional stop-drain URB cancellation after ERROR: do not pollute FeedbackInvalidCount */
    } else if (isBadStart) {
        /* Fallback trigger (a): Sparse FB hit BAD_START_FRAME -> latch off sparse seamlessly */
        if (wasSparse && streamState == NUDDC_STATE_RUNNING && !isFatalIo) {
            NuddcLatchOffSparseFbLocked(eng, FALSE);
        }
        eng->FbFrameSeeded = 0U;
        eng->ConsecutiveFbErrors++;
        eng->Pacing.FeedbackInvalidCount++;
        if (eng->ConsecutiveFbErrors >= 2U || !devCtx->HasBusInterface) {
            forceAsap = TRUE;
        }
    } else {
        /* Fallback trigger (a): Sparse FB URB error while running -> latch off sparse */
        if (wasSparse && streamState == NUDDC_STATE_RUNNING && !isFatalIo) {
            NuddcLatchOffSparseFbLocked(eng, TRUE);
        }
        eng->ConsecutiveFbErrors++;
        eng->Pacing.FeedbackInvalidCount++;
        if (isFatalIo || lowStack) {
            NuddcFailStreamOnFbLossLockedCold(
                devCtx, hdr, &streamState, &wakeUserOnErr, &asioErrEvent, &ownerOnErr);
        }
    }

    if (streamState == NUDDC_STATE_RUNNING &&
        ReadAcquire(&devCtx->HardwarePresent) != 0 &&
        !isFatalIo &&
        !lowStack &&
        eng->ConsecutiveFbErrors < NUDDC_MAX_CONSEC_URB_ERRS &&
        NuddcPrepareFbSlotLocked(devCtx, slot, forceAsap, &fbPlan)) {
        shouldResubmit = TRUE;
    } else {
        slot->InUse             = 0U;
        slot->UsedExplicitFrame = 0U;
        slot->UsedSparse1Pkt    = 0U;
        if (streamState == NUDDC_STATE_RUNNING &&
            hot->FbSlots[0].InUse == 0U &&
            hot->FbSlots[1].InUse == 0U) {
            NuddcFailStreamOnFbLossLockedCold(
                devCtx, hdr, &streamState, &wakeUserOnErr, &asioErrEvent, &ownerOnErr);
        }
    }

    NuddcReleaseEngineLock(&hot->LockLine.SpinLock, atDpc, oldIrql);

    if (shouldResubmit) {
        if (!NuddcDispatchPreparedFbSlot(&fbPlan, syncDepth)) {
            atDpc = NuddcAcquireEngineLock(&hot->LockLine.SpinLock, &oldIrql);
            slot->InUse             = 0U;
            slot->UsedExplicitFrame = 0U;
            slot->UsedSparse1Pkt    = 0U;
            streamState = ReadAcquire(&devCtx->StreamState);
            if (streamState == NUDDC_STATE_RUNNING &&
                hot->FbSlots[0].InUse == 0U &&
                hot->FbSlots[1].InUse == 0U) {
                hdr = NuddcGetActiveAsioHdrLocked(devCtx);
                NuddcFailStreamOnFbLossLockedCold(
                    devCtx, hdr, &streamState, &wakeUserOnErr, &asioErrEvent, &ownerOnErr);
            }
            NuddcReleaseEngineLock(&hot->LockLine.SpinLock, atDpc, oldIrql);
            refsToRelease++; /* Failed resubmit: release slot ref as well as execution pin */
        }
        /* On dispatch success, slot's 1 ref transferred to resubmitted FB URB;
         * execution pin (refsToRelease == 1) remains held until final release below. */
    } else {
        refsToRelease++; /* Retired slot: release slot ref as well as execution pin */
    }

    if (wakeUserOnErr) {
        if (asioErrEvent != NULL) {
            KeSetEvent(asioErrEvent, IO_NO_INCREMENT, FALSE);
        } else if (ownerOnErr == NUDDC_OWNER_WASAPI) {
            NuddcKsSignalAllNotifyEvents(devCtx);
        }
    }

    /* Batch release retired slot ref (if any) + execution pin in 1 LOCK XADD */
    NuddcReleaseActiveUrbRefs(hot, refsToRelease);
}

/* =========================================================================
 * Isoch OUT URB Completion (DISPATCH_LEVEL, Single Merged SpinLock, Zero FPU)
 * ========================================================================= */

C_ASSERT(NUDDC_KS_MAX_NOTIFY_EVENTS == 8);

/* Zero-array scalar 8-slot PKEVENT pack (eliminates /GS stack buffer in NuddcOutUrbCompletion) */
typedef struct _NUDDC_WAVERT_EVENT_PACK {
    PKEVENT E0;
    PKEVENT E1;
    PKEVENT E2;
    PKEVENT E3;
    PKEVENT E4;
    PKEVENT E5;
    PKEVENT E6;
    PKEVENT E7;
    uint32_t Count;
} NUDDC_WAVERT_EVENT_PACK;

C_ASSERT(FIELD_OFFSET(NUDDC_WAVERT_EVENT_PACK, E7) == (7U * sizeof(PKEVENT)));

static __declspec(noinline) void
NuddcCaptureWaveRtEventsLocked(
    _In_    PNUDDC_KS_STATE Ks,
    _Inout_ NUDDC_WAVERT_EVENT_PACK* Pack
)
{
    PKEVENT* dst   = &Pack->E0;
    uint32_t limit = Ks->NotifyEventCount;
    uint32_t i;

    if (limit > NUDDC_KS_MAX_NOTIFY_EVENTS) {
        limit = NUDDC_KS_MAX_NOTIFY_EVENTS;
    }
    for (i = 0U; i < limit; ++i) {
        PKEVENT ev = Ks->NotifyEvents[i];
        if (ev != NULL && Pack->Count < NUDDC_KS_MAX_NOTIFY_EVENTS) {
            ObReferenceObject(ev);
            dst[Pack->Count++] = ev;
        }
    }
}

static __declspec(noinline) void
NuddcSignalWaveRtEventPack(
    _In_ const NUDDC_WAVERT_EVENT_PACK* Pack
)
{
    const PKEVENT* src = &Pack->E0;
    uint32_t       cnt = Pack->Count;
    uint32_t       i;

    if (cnt > NUDDC_KS_MAX_NOTIFY_EVENTS) {
        cnt = NUDDC_KS_MAX_NOTIFY_EVENTS;
    }
    for (i = 0U; i < cnt; ++i) {
        if (src[i] != NULL) {
            KeSetEvent(src[i], IO_NO_INCREMENT, FALSE);
            ObDereferenceObjectDeferDelete(src[i]);
        }
    }
}

/* Outlined cold helper: rare live Queue expansion (0.00% of steady-state DPCs) */
static __declspec(noinline) void
NuddcTryExpandOutSlotLockedCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ LONG Owner,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _In_ BOOLEAN HasCurBusFrame,
    _In_ ULONG CurBusFrame,
    _In_ uint32_t MaxOutSlots,
    _Inout_ NUDDC_OUT_SUBMIT_PLAN* Plan0,
    _Inout_ NUDDC_OUT_SUBMIT_PLAN* Plan1,
    _Inout_ uint32_t* InOutPlanCount,
    _Inout_ PBOOLEAN InOutShouldSignal
)
{
    PNUDDC_HOT_RUNTIME   hot         = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng         = &hot->Engine;
    BOOLEAN              allowExpand = TRUE;
    PNUDDC_OUT_URB_SLOT  freeSlot    = NULL;
    uint32_t             i;

    if (Owner == NUDDC_OWNER_ASIO && Hdr != NULL && eng->PrerollFramesRemaining == 0U) {
        uint32_t nextUrbMs = eng->ActiveTuning.EffectiveUrbMs;
        uint32_t nextUrbFrames;
        uint64_t wIdx = (uint64_t)ReadAcquire64((volatile LONG64*)&Hdr->Producer.WriteFrameIndex);
        uint64_t rFill = (wIdx >= eng->SubmittedFrameIndex &&
                          (wIdx - eng->SubmittedFrameIndex) <= (uint64_t)eng->ActiveRingCapFrames)
                       ? (wIdx - eng->SubmittedFrameIndex)
                       : 0ULL;
        if (eng->PoolMaxUrbMs > 0U && nextUrbMs > (uint32_t)eng->PoolMaxUrbMs) {
            nextUrbMs = (uint32_t)eng->PoolMaxUrbMs;
        }
        nextUrbFrames = (uint32_t)((eng->Pacing.Rate32_32 * (uint64_t)(nextUrbMs * 8U)) >> 32) + 8U;
        if (eng->AsioUrbRampHoldCount > 0U || rFill < (uint64_t)nextUrbFrames * 2ULL) {
            allowExpand = FALSE;
            if (DevCtx->Shm.NotifyEvent != NULL &&
                ((uint32_t)ReadAcquire((volatile LONG*)&Hdr->Producer.ProducerFlags) &
                 NUDDC_PROD_FLAG_WAITING) != 0U) {
                *InOutShouldSignal = TRUE;
            }
        }
    }

    if (!allowExpand) {
        return;
    }

    for (i = 0U; i < MaxOutSlots; ++i) {
        if (hot->OutSlots[i].InUse == 0U) {
            freeSlot = &hot->OutSlots[i];
            break;
        }
    }
    if (freeSlot == NULL) {
        return;
    }

    {
        NUDDC_OUT_SUBMIT_PLAN* dstPlan = (*InOutPlanCount == 0U) ? Plan0 : Plan1;
        freeSlot->InUse = 1U;
        eng->ActiveOutCount++;
        if (NuddcPrepareOutSlotLocked(
                DevCtx,
                Owner,
                Hdr,
                freeSlot,
                FALSE,
                HasCurBusFrame,
                CurBusFrame,
                dstPlan,
                InOutShouldSignal)) {
            InterlockedIncrement(&hot->DrainLine.TotalActiveUrbCount);
            (*InOutPlanCount)++;
        } else {
            NuddcResetOutSlotLocked(hot, freeSlot);
            NuddcUpdateSafeReadLocked(hot, Hdr);
        }
    }
}

/* Outlined cold helper: rare OUT URB error classification inside SpinLock */
static __declspec(noinline) BOOLEAN
NuddcClassifyOutErrorLockedCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN IsFatalIo,
    _In_ BOOLEAN LowStack,
    _In_ BOOLEAN IsBadStart,
    _Out_ PBOOLEAN OutForceAsap
)
{
    PNUDDC_STREAM_ENGINE eng = &DevCtx->Hot->Engine;

    *OutForceAsap = FALSE;

    if (IsFatalIo || LowStack) {
        return TRUE;
    }
    if (IsBadStart) {
        eng->BadStartFrameCount++;
        eng->ConsecutiveBadStartFrames++;
        eng->ExplicitFrameSeeded = 0U;
        eng->FbFrameSeeded       = 0U;
        if (eng->ConsecutiveBadStartFrames >= NUDDC_MAX_CONSEC_BAD_START) {
            return TRUE;
        }
        /* After 4 consecutive BAD_START_FRAMEs (even after margin widening),
         * fall back to ASAP even when HasBusInterface == TRUE so high-IST USB4/hub
         * controllers keep streaming cleanly instead of faulting into ERROR. */
        if (!DevCtx->HasBusInterface || eng->ConsecutiveBadStartFrames >= 4U) {
            *OutForceAsap = TRUE;
        }
        return FALSE;
    }

    eng->ConsecutiveOutErrors++;
    return (eng->ConsecutiveOutErrors >= NUDDC_MAX_CONSEC_URB_ERRS) ? TRUE : FALSE;
}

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
    ULONG_PTR               curSp               = (ULONG_PTR)&ioStatus;
    uint8_t                 syncDepth           = 0U;
    BOOLEAN                 lowStack            = FALSE;
    BOOLEAN                 wasChained          = (slot->UsedChainedMdl != 0U) ? TRUE : FALSE;
    PURB                    urb                 = slot->UrbPtr[slot->PoolIdxInFlight];
    uint32_t                dropped             = 0U;
    USBD_STATUS             urbStatus           = USBD_STATUS_SUCCESS;
    BOOLEAN                 isBadStart          = FALSE;
    BOOLEAN                 stopOnErr           = FALSE;
    BOOLEAN                 retireSlot          = FALSE;
    BOOLEAN                 forceAsap           = FALSE;
    BOOLEAN                 shouldSignal        = FALSE;
    BOOLEAN                 telemFull           = FALSE;
    ULONG                   curBusFrame         = 0UL;
    BOOLEAN                 hasCurBusFrame      = FALSE;
    NUDDC_OUT_SUBMIT_PLAN   plan0;
    NUDDC_OUT_SUBMIT_PLAN   plan1;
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
     */
    if (devCtx->HasBusInterface &&
        eng->ActiveTuning.StartMode == NUDDC_START_EXPLICIT_FRAME &&
        (isBadStart || eng->ExplicitFrameSeeded == 0U)) {
        if (NT_SUCCESS(devCtx->BusInterface.QueryBusTime(
                devCtx->BusInterface.BusContext, &curBusFrame))) {
            hasCurBusFrame = TRUE;
        }
    }

    /* --- SINGLE MERGED SPINLOCK HOLD (completion + reclaim + resubmit/expand prep) --- */
    atDpc = NuddcAcquireEngineLock(&hot->LockLine.SpinLock, &oldIrql);

    {
        BOOLEAN           wasPreroll     = (slot->UsedPreroll != 0U) ? TRUE : FALSE;
        BOOLEAN           wasPostroll    = (slot->UsedPostroll != 0U) ? TRUE : FALSE;
        BOOLEAN           submitPostroll = FALSE;
        NUDDC_SHM_HEADER* hdr;
        BOOLEAN           dataSourceValid;
        uint32_t          maxOutSlots;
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
        }

        if (!isStopCancel && !wasPostroll) {
            if (isFatalIo || lowStack || isBadStart || !NT_SUCCESS(ioStatus) || !USBD_SUCCESS(urbStatus)) {
                stopOnErr = NuddcClassifyOutErrorLockedCold(
                    devCtx,
                    isFatalIo,
                    lowStack,
                    isBadStart,
                    &forceAsap
                );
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
                 * TimingSeq seqlock protecting (PresentedFrames, LastDpcQpcTicks).
                 * Maintained in kernel-private engine state (always even at rest)
                 * and published write-only into UserMode-writable Page 0.
                 */
                LONG tSeq = eng->TimingSeq;
                eng->PresentedFrames += (uint64_t)slot->SubmittedFrames;

                WriteNoFence((volatile LONG*)&hdr->Consumer.TimingSeq, tSeq + 1L);
                _ReadWriteBarrier();
                WriteNoFence64((volatile LONG64*)&hdr->Consumer.PresentedFrames, (LONG64)eng->PresentedFrames);
                WriteNoFence64((volatile LONG64*)&hdr->Consumer.LastDpcQpcTicks, (LONG64)qpcStart.QuadPart);
                eng->TimingSeq = tSeq + 2L;
                WriteRelease((volatile LONG*)&hdr->Consumer.TimingSeq, eng->TimingSeq);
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
            WriteRelease(&devCtx->StreamState, NUDDC_STATE_ERROR);
            streamState = NUDDC_STATE_ERROR;
            if (hdr != NULL) {
                WriteRelease((volatile LONG*)&hdr->Consumer.StreamState, NUDDC_STATE_ERROR);
            }
        }

        dataSourceValid = (owner == NUDDC_OWNER_ASIO)
                        ? (hdr != NULL)
                        : (owner == NUDDC_OWNER_WASAPI &&
                           devCtx->Ks.BufferAttached != 0U &&
                           devCtx->Ks.WaveRtKernelVa != NULL &&
                           devCtx->Ks.BufferFrames > 0U);

        /* Graceful click-free stop post-roll submits 16 ms fade+silence while STOPPING */
        if (!stopOnErr &&
            !isStopCancel &&
            !isFatalIo &&
            !lowStack &&
            streamState == NUDDC_STATE_STOPPING &&
            eng->DrainingPostroll != 0U &&
            eng->PostrollUrbsRemaining > 0U &&
            ReadAcquire(&devCtx->HardwarePresent) != 0 &&
            ReadAcquire(&devCtx->DeviceInD0) != 0) {
            submitPostroll = TRUE;
        } else if (stopOnErr ||
                   streamState != NUDDC_STATE_RUNNING ||
                   ReadAcquire(&devCtx->HardwarePresent) == 0 ||
                   !dataSourceValid) {
            retireSlot = TRUE;
        } else if (eng->ActiveOutCount > eng->ActiveTuning.EffectiveQueueCount) {
            /* Live tuning queue contraction on URB boundary */
            retireSlot = TRUE;
        }

        if (submitPostroll) {
            if (NuddcPrepareOutPostrollLockedCold(devCtx, slot, &plan0)) {
                eng->PostrollUrbsRemaining--;
                planCount = 1U;
            } else {
                eng->PostrollUrbsRemaining = 0U;
                eng->DrainingPostroll      = 0U;
                slot->InUse                = 0U;
                if (eng->ActiveOutCount > 0U) {
                    eng->ActiveOutCount--;
                }
                refsToRelease++;
            }
        } else if (retireSlot) {
            slot->InUse = 0U;
            if (eng->ActiveOutCount > 0U) {
                eng->ActiveOutCount--;
            }
            if (!wasPostroll && eng->DrainingPostroll == 0U) {
                NuddcUpdateSafeReadLocked(hot, hdr);
            }
            refsToRelease++;
        } else {
            /* Prepare current slot resubmission inside the same SpinLock hold */
            if (NuddcPrepareOutSlotLocked(
                    devCtx,
                    owner,
                    hdr,
                    slot,
                    forceAsap,
                    hasCurBusFrame,
                    curBusFrame,
                    &plan0,
                    &shouldSignal)) {
                planCount = 1U;
            } else {
                NuddcResetOutSlotLocked(hot, slot);
                NuddcUpdateSafeReadLocked(hot, hdr);
                refsToRelease++;
            }

            /* Live queue expansion (outlined cold helper: keeps steady-state DPC L1I compact) */
            maxOutSlots = (eng->PoolOutSlots > 0U && eng->PoolOutSlots <= NUDDC_OUT_URB_SLOTS)
                        ? (uint32_t)eng->PoolOutSlots
                        : NUDDC_OUT_URB_SLOTS;
            if (eng->ActiveOutCount < eng->ActiveTuning.EffectiveQueueCount &&
                eng->ActiveOutCount < maxOutSlots &&
                planCount < 2U) {
                NuddcTryExpandOutSlotLockedCold(
                    devCtx,
                    owner,
                    hdr,
                    hasCurBusFrame,
                    curBusFrame,
                    maxOutSlots,
                    &plan0,
                    &plan1,
                    &planCount,
                    &shouldSignal
                );
            }
        }
        NT_ASSERT(planCount <= 2U);

        /* If prepare failure left 0 active OUT URBs while RUNNING, fail cleanly into ERROR */
        if (eng->ActiveOutCount == 0U && streamState == NUDDC_STATE_RUNNING) {
            WriteRelease(&devCtx->StreamState, NUDDC_STATE_ERROR);
            streamState = NUDDC_STATE_ERROR;
            stopOnErr   = TRUE;
            if (hdr != NULL) {
                WriteRelease((volatile LONG*)&hdr->Consumer.StreamState, NUDDC_STATE_ERROR);
            }
            if (owner == NUDDC_OWNER_WASAPI && waveRtPack.Count == 0U) {
                NuddcCaptureWaveRtEventsLocked(&devCtx->Ks, &waveRtPack);
            }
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
         */
        if (owner == NUDDC_OWNER_WASAPI && !submitPostroll && !wasPostroll) {
            NuddcKsPublishPosSnapLocked(
                devCtx,
                (streamState == NUDDC_STATE_RUNNING) ? TRUE : FALSE
            );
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
     * is outlined into NuddcHandleOutDispatchFailCold.
     */
    for (i = 0U; i < planCount; ++i) {
        NUDDC_OUT_SUBMIT_PLAN* pCur = (i == 0U) ? &plan0 : &plan1;
        BOOLEAN                chainedInvalid = FALSE;
        if (!NuddcDispatchPreparedOutSlot(pCur, &chainedInvalid, syncDepth)) {
            if (chainedInvalid && pCur->UseChainedMdl != 0U &&
                NuddcRetryChainedOutFallback(devCtx, pCur)) {
                continue;
            }
            NuddcHandleOutDispatchFailCold(
                devCtx,
                pCur,
                chainedInvalid,
                qpcStart,
                &asioNotifyEvent,
                &wakeWaveRtAfterFail
            );
            refsToRelease++;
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

/* =========================================================================
 * Post-Hot-Block Outlined Cold DPC Recovery & Telemetry Helpers
 * (Strictly non-paged .text; never placed in PAGE section)
 * ========================================================================= */

static __declspec(noinline) BOOLEAN
NuddcRetryChainedOutFallback(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _Inout_ NUDDC_OUT_SUBMIT_PLAN* Plan
)
{
    PNUDDC_HOT_RUNTIME   hot  = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng  = &hot->Engine;
    PNUDDC_OUT_URB_SLOT  slot = Plan->Slot;
    KIRQL                oldIrql;

    if (Plan->UseChainedMdl == 0U ||
        slot == NULL ||
        slot->DmaBuf == NULL ||
        Plan->ZeroCopyVa == NULL ||
        Plan->ZeroCopyVa2 == NULL ||
        Plan->FirstBytes > slot->DmaBufBytes ||
        Plan->SecondBytes > (slot->DmaBufBytes - Plan->FirstBytes)) {
        return FALSE;
    }

    RtlCopyMemory(slot->DmaBuf, Plan->ZeroCopyVa, Plan->FirstBytes);
    RtlCopyMemory(((uint8_t*)slot->DmaBuf) + Plan->FirstBytes, Plan->ZeroCopyVa2, Plan->SecondBytes);

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    eng->ChainedMdlFallbackLatched = 1U;
    slot->UsedZeroCopy             = 0U;
    slot->UsedChainedMdl           = 0U;
    if (ReadAcquire(&DevCtx->ActiveStreamOwner) == NUDDC_OWNER_ASIO) {
        hot->ZcLine.ZcStartFrames[slot->SlotIndex] = ~0ULL;
    }
    if (eng->ZeroCopyUrbCount > 0ULL) {
        eng->ZeroCopyUrbCount--;
    }
    eng->CopyFallbackUrbCount++;
    NuddcUpdateSafeReadLocked(hot, NuddcGetActiveAsioHdrLocked(DevCtx));
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);

    Plan->UseZeroCopy   = 0U;
    Plan->UseChainedMdl = 0U;
    Plan->ShmDmaMdl     = NULL;
    {
        PURB urb = slot->UrbPtr[Plan->PoolIdx];
        if (urb != NULL) {
            uint32_t pktIdx;
            for (pktIdx = 0U; pktIdx < Plan->NumPackets; ++pktIdx) {
                urb->UrbIsochronousTransfer.IsoPacket[pktIdx].Length = 0UL;
                urb->UrbIsochronousTransfer.IsoPacket[pktIdx].Status = 0;
            }
        }
    }
    return NuddcDispatchPreparedOutSlot(Plan, NULL, 0U);
}

static __declspec(noinline) void
NuddcHandleOutDispatchFailCold(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ const NUDDC_OUT_SUBMIT_PLAN* Plan,
    _In_ BOOLEAN ChainedInvalid,
    _In_ LARGE_INTEGER QpcStart,
    _Inout_ PKEVENT* InOutAsioNotifyEvent,
    _Inout_ PBOOLEAN InOutWakeWaveRtAfterFail
)
{
    PNUDDC_HOT_RUNTIME   hot        = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng        = &hot->Engine;
    PNUDDC_OUT_URB_SLOT  failedSlot = Plan->Slot;
    LONG                 curOwner;
    LONG                 curState;
    NUDDC_SHM_HEADER*    curHdr;
    KIRQL                oldIrql;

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
        KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
        return;
    }

    NuddcUpdateSafeReadLocked(hot, curHdr);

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
            *InOutWakeWaveRtAfterFail = TRUE;
        }
    }

    /* Never leave StreamState == RUNNING with 0 active OUT URBs */
    if (eng->ActiveOutCount == 0U && curState == NUDDC_STATE_RUNNING) {
        WriteRelease(&DevCtx->StreamState, NUDDC_STATE_ERROR);
        curState = NUDDC_STATE_ERROR;
        if (curHdr != NULL) {
            WriteRelease((volatile LONG*)&curHdr->Consumer.StreamState, NUDDC_STATE_ERROR);
        }
        if (curOwner == NUDDC_OWNER_ASIO && *InOutAsioNotifyEvent == NULL &&
            DevCtx->Shm.NotifyEvent != NULL) {
            /* Safe without ObRef: caller NuddcOutUrbCompletion holds +1 execution pin past KeSetEvent. */
            *InOutAsioNotifyEvent = DevCtx->Shm.NotifyEvent;
        } else if (curOwner == NUDDC_OWNER_WASAPI) {
            *InOutWakeWaveRtAfterFail = TRUE;
        }
    }

    if (curOwner == NUDDC_OWNER_WASAPI) {
        NuddcKsPublishPosSnapLocked(
            DevCtx,
            (curState == NUDDC_STATE_RUNNING) ? TRUE : FALSE
        );
    }

    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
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

static __declspec(noinline) NTSTATUS
NuddcStreamSetTelemetryLeaseLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDFFILEOBJECT FileObject,
    _In_ BOOLEAN Enable
)
{
    PNUDDC_HOT_RUNTIME   hot    = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng    = &hot->Engine;
    PNUDDC_FILE_CONTEXT  fctx   = NuddcGetFileContext(FileObject);
    NTSTATUS             status = STATUS_SUCCESS;
    KIRQL                oldIrql;

    if (fctx == NULL) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (Enable) {
        if (fctx->CleanedUp != FALSE) {
            status = STATUS_FILE_CLOSED;
        } else if (!fctx->HoldsTelemetryLease) {
            fctx->HoldsTelemetryLease = TRUE;
            eng->TelemetryLeaseCount++;
        }
    } else {
        if (fctx->HoldsTelemetryLease) {
            fctx->HoldsTelemetryLease = FALSE;
            if (eng->TelemetryLeaseCount > 0U) {
                eng->TelemetryLeaseCount--;
            }
        }
    }
    NuddcRefreshEffectiveTelemLocked(eng);
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
    return status;
}

__declspec(noinline) void
NuddcStreamCleanupFileLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDFFILEOBJECT FileObject
)
{
    PNUDDC_HOT_RUNTIME   hot;
    PNUDDC_STREAM_ENGINE eng;
    PNUDDC_FILE_CONTEXT  fctx;
    KIRQL                oldIrql;

    if (DevCtx == NULL || DevCtx->Hot == NULL || FileObject == NULL) {
        return;
    }

    hot  = DevCtx->Hot;
    eng  = &hot->Engine;
    fctx = NuddcGetFileContext(FileObject);
    if (fctx == NULL) {
        return;
    }

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    fctx->CleanedUp = TRUE;
    if (fctx->HoldsTelemetryLease) {
        fctx->HoldsTelemetryLease = FALSE;
        if (eng->TelemetryLeaseCount > 0U) {
            eng->TelemetryLeaseCount--;
        }
        NuddcRefreshEffectiveTelemLocked(eng);
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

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

/* Shared snapshot & format commit helpers (used by stream_engine, ks_bus, ioctl) */
__declspec(noinline) void
NuddcStreamLiveTuningSnapshotLocked(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _Out_ NUDDC_LIVE_TUNING_SNAPSHOT* Snap
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    Snap->ActiveTuning              = eng->ActiveTuning;
    Snap->RateHz                    = (eng->SampleRateHz != 0U) ? eng->SampleRateHz : 44100U;
    Snap->IsWasapiWithBuf           = (ReadAcquire(&DevCtx->ActiveStreamOwner) == NUDDC_OWNER_WASAPI &&
                                       DevCtx->Ks.BufferAttached != 0U &&
                                       DevCtx->Ks.BufferFrames > 0U) ? 1U : 0U;
    Snap->KsPacketMode              = (DevCtx->Ks.BufferAttached != 0U)
                                    ? NuddcKsIsPacketModeLocked(DevCtx)
                                    : 0U;
    Snap->KsFrameStrideBytes        = (DevCtx->Ks.BufferAttached != 0U &&
                                       DevCtx->Ks.FrameStrideBytes != 0U)
                                    ? DevCtx->Ks.FrameStrideBytes
                                    : (uint8_t)NUDDC_FRAME_STRIDE_BYTES;
    Snap->ChainedMdlFallbackLatched = eng->ChainedMdlFallbackLatched;
    Snap->KsBufferFrames            = DevCtx->Ks.BufferFrames;
    Snap->KsNotificationCount       = DevCtx->Ks.NotificationCount;
    Snap->StreamState               = ReadAcquire(&DevCtx->StreamState);
    Snap->RequestedPrerollMs        = eng->RequestedPrerollMs;
    Snap->PoolAllocated             = eng->PoolAllocated;
    Snap->PoolMaxUrbMs              = eng->PoolMaxUrbMs;
    Snap->PoolOutSlots              = eng->PoolOutSlots;
    Snap->PoolMaxFbUrbMs            = eng->PoolMaxFbUrbMs;
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

__declspec(noinline) BOOLEAN
NuddcStreamCommitFormatLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN IsAsio,
    _In_ uint32_t ExpectedTuningGen,
    _In_ uint32_t SampleRateHz,
    _In_ int8_t RateSlot,
    _In_ uint32_t FormatTag,
    _In_ uint32_t BufferFrames,
    _In_ uint32_t SilenceWord,
    _In_ const NUDDC_ALT_CAP* AltCap,
    _In_ const NUDDC_TUNING_PARAMS* ClampedTuning,
    _In_ uint16_t NewRequestedPrerollMs,
    _In_ uint32_t RingCap
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (eng->ActiveTuning.TuningGeneration != ExpectedTuningGen) {
        KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
        return FALSE;
    }

    eng->SampleRateHz       = SampleRateHz;
    eng->FormatTag          = FormatTag;
    eng->SilenceWord        = SilenceWord;
    eng->ActiveRateSlot     = RateSlot;
    eng->ActiveAltCap       = *AltCap;
    eng->ActiveTuning       = *ClampedTuning;
    eng->RequestedPrerollMs = NewRequestedPrerollMs;
    NuddcRefreshEffectiveTelemLocked(eng);

    if (IsAsio) {
        eng->AsioBufferFrames    = BufferFrames;
        eng->ActiveRingCapFrames = RingCap;
        eng->ActiveRingMask      = RingCap - 1U;
        NuddcPublishTuningToShmLocked(DevCtx, FALSE);
    }

    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
    return TRUE;
}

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
    uint32_t             i;
    KIRQL                oldIrql;

    *OutTargetQueue = 0U;
    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (eng->ActiveTuning.TuningGeneration != ClampedTuning->TuningGeneration) {
        KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
        return FALSE;
    }
    eng->ActiveTuning           = *ClampedTuning;
    NuddcRefreshEffectiveTelemLocked(eng);
    eng->Pacing                 = *InitPacing;
    eng->ActiveRateSlot         = RateSlot;
    eng->PpmCacheHit            = PpmCacheHit;
    eng->PrerollFramesRemaining = PrecomputedPrerollFrames;

    /*
     * For WASAPI PAUSE->RUN, resume seamlessly at CompletedFrames (0 on fresh STOP->RUN)
     * and explicitly clear stale LastCompletedQpcTicks (synced to PosSnap via seqlock) so
     * GetOutputStreamPresentationPosition pairs CompletedFrames with fresh QPC until the
     * first post-resume URB completes.
     */
    if (Owner == NUDDC_OWNER_WASAPI) {
        PNUDDC_KS_STATE ks = &DevCtx->Ks;
        eng->SubmittedFrameIndex   = ks->CompletedFrames;
        ks->LastCompletedQpcTicks  = 0ULL;
        ks->PlayRingCursorFrames   = (ks->BufferFrames > 0U)
                                   ? (uint32_t)(ks->CompletedFrames % (uint64_t)ks->BufferFrames)
                                   : 0U;
        ks->SubmitRingCursorFrames = ks->PlayRingCursorFrames;
        ks->PacketFrameAccum       = (ks->NotificationCount > 0U && ks->PacketFrames > 0U)
                                   ? (uint32_t)(ks->CompletedFrames % (uint64_t)ks->PacketFrames)
                                   : 0U;
        NuddcKsPublishPosSnapLocked(DevCtx, FALSE);
    } else {
        eng->ActiveRingCapFrames = PrecomputedAsioRingCap;
        eng->ActiveRingMask      = PrecomputedAsioRingCap - 1U;
        eng->SubmittedFrameIndex = 0ULL;
    }

    for (i = 0U; i < NUDDC_OUT_URB_SLOTS; ++i) {
        hot->ZcLine.ZcStartFrames[i] = ~0ULL;
    }

    eng->SafeReadFrameIndex      = eng->SubmittedFrameIndex;
    eng->LastNotifiedWriteIdx    = ~0ULL;
    eng->LastOutEndedWithSilence = 1U;

    /* Zero contiguous hot (124B) & cold per-session reset blocks in 2 compact RtlZeroMemory calls */
    RtlZeroMemory(
        &eng->TotalFramesSent,
        FIELD_OFFSET(NUDDC_STREAM_ENGINE, PrerollFramesRemaining) - FIELD_OFFSET(NUDDC_STREAM_ENGINE, TotalFramesSent)
    );
    RtlZeroMemory(
        &eng->DpcIntervalCount,
        sizeof(NUDDC_STREAM_ENGINE) - FIELD_OFFSET(NUDDC_STREAM_ENGINE, DpcIntervalCount)
    );

    if (Hdr != NULL) {
        NuddcPublishTuningToShmLocked(DevCtx, FALSE);
    }
    *OutTargetQueue = eng->ActiveTuning.EffectiveQueueCount;
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
    return TRUE;
}

static __declspec(noinline) void
NuddcStreamStartSeedFramesLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ ULONG CurFrame
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;
    uint32_t             baseFrame;
    uint32_t             initUrbMs;
    BOOLEAN              initSparse;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    baseFrame  = CurFrame + eng->ActiveTuning.StartMarginFrames;
    initUrbMs  = eng->ActiveTuning.EffectiveUrbMs;
    initSparse = ((eng->ActiveTuning.ExtFlags & NUDDC_EXT_REQ_FB_SPARSE_1PKT) != 0U &&
                  eng->ActiveTuning.StartMode == NUDDC_START_EXPLICIT_FRAME &&
                  eng->ActiveTuning.FbPhaseAlign != 0U &&
                  eng->FbSparseFallbackLatched == 0U) ? TRUE : FALSE;

    if (initUrbMs == 0U) {
        initUrbMs = 1U;
    }
    eng->NextOutStartFrame   = baseFrame;
    eng->ExplicitFrameSeeded = 1U;
    eng->OutFrameEverSeeded  = (eng->ActiveTuning.StartMode == NUDDC_START_EXPLICIT_FRAME)
                             ? 1U : 0U;
    /*
     * Sparse 1-pkt FB IN (bInterval=4, ESIT at uFrame 0) aligns to
     * (baseFrame + initUrbMs, uFrame 0) -- ~50-125 us AFTER OUT URB #0 ends at
     * (baseFrame + initUrbMs - 1, uFrame 7) for clean MSI coalescing;
     * contiguous FB aligns to baseFrame.
     */
    eng->NextFbStartFrame    = initSparse ? (baseFrame + initUrbMs) : baseFrame;
    eng->FbFrameSeeded       = (eng->ActiveTuning.FbPhaseAlign != 0U &&
                                eng->ActiveTuning.StartMode == NUDDC_START_EXPLICIT_FRAME)
                             ? 1U : 0U;
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

static __declspec(noinline) BOOLEAN
NuddcStreamStartPrepFbSlotLocked(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_  uint32_t SlotIndex,
    _Out_ NUDDC_FB_SUBMIT_PLAN* OutPlan
)
{
    PNUDDC_HOT_RUNTIME hot = DevCtx->Hot;
    BOOLEAN            fbPrepared;
    KIRQL              oldIrql;

    OutPlan->Valid = 0U;
    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    hot->FbSlots[SlotIndex].InUse             = 1U;
    hot->FbSlots[SlotIndex].UsedExplicitFrame = 0U;
    hot->FbSlots[SlotIndex].UsedSparse1Pkt    = 0U;
    fbPrepared = NuddcPrepareFbSlotLocked(DevCtx, &hot->FbSlots[SlotIndex], FALSE, OutPlan);
    if (!fbPrepared) {
        hot->FbSlots[SlotIndex].InUse             = 0U;
        hot->FbSlots[SlotIndex].UsedExplicitFrame = 0U;
        hot->FbSlots[SlotIndex].UsedSparse1Pkt    = 0U;
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
    return fbPrepared;
}

static __declspec(noinline) void
NuddcStreamStartRollbackFbSlotLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t SlotIndex
)
{
    PNUDDC_HOT_RUNTIME hot = DevCtx->Hot;
    KIRQL              oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    hot->FbSlots[SlotIndex].InUse             = 0U;
    hot->FbSlots[SlotIndex].UsedExplicitFrame = 0U;
    hot->FbSlots[SlotIndex].UsedSparse1Pkt    = 0U;
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

static __declspec(noinline) BOOLEAN
NuddcStreamStartPrepOutBatchLocked(
    _In_    PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_    LONG Owner,
    _In_opt_ NUDDC_SHM_HEADER* Hdr,
    _Out_writes_(NUDDC_OUT_URB_SLOTS) NUDDC_OUT_SUBMIT_PLAN* Plans,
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

    if (ReadAcquire(&DevCtx->StreamState) != NUDDC_STATE_RUNNING || targetQueue == 0U) {
        prepFailed = TRUE;
    } else {
        for (i = 0U; i < targetQueue; ++i) {
            hot->OutSlots[i].InUse = 1U;
            eng->ActiveOutCount++;
            if (NuddcPrepareOutSlotLocked(
                    DevCtx,
                    Owner,
                    Hdr,
                    &hot->OutSlots[i],
                    FALSE,
                    FALSE,
                    0UL,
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

    if (prepFailed && planCount > 0U) {
        uint32_t k;
        for (k = 0U; k < planCount; ++k) {
            NuddcResetOutSlotLocked(hot, Plans[k].Slot);
            refsToRelease++;
        }
        NuddcUpdateSafeReadLocked(hot, Hdr);
        planCount = 0U;
    } else if (prepFailed) {
        NuddcUpdateSafeReadLocked(hot, Hdr);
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
    NuddcUpdateSafeReadLocked(hot, Hdr);
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

static __declspec(noinline) BOOLEAN
NuddcStreamStopBeginLocked(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_  LONG PrevOwner,
    _In_  BOOLEAN ReturnToAlt0,
    _In_  BOOLEAN MarkErrorState,
    _In_  BOOLEAN GracefulPostroll,
    _In_  BOOLEAN ForSuspend,
    _In_  uint32_t PrecomputedFadeFrames,
    _In_  uint32_t PrecomputedFadeStepQ30,
    _Out_ uint32_t* OutPostrollDrainMs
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
    doGraceful = (GracefulPostroll &&
                  ReturnToAlt0 &&
                  !MarkErrorState &&
                  prevState == NUDDC_STATE_RUNNING &&
                  eng->RunningBiasActive != 0U &&
                  eng->ActiveOutCount > 0U &&
                  ReadAcquire(&DevCtx->HardwarePresent) != 0 &&
                  ReadAcquire(&DevCtx->DeviceInD0) != 0 &&
                  DevCtx->OutIsochPipe != NULL) ? TRUE : FALSE;

    eng->PostrollFadeStepQ30         = 0U;
    eng->PostrollFadeUQ30            = 0U;
    eng->PostrollFadeRemainingFrames = 0U;

    if (doGraceful) {
        uint32_t effUrbMs     = eng->ActiveTuning.EffectiveUrbMs;
        uint32_t postrollUrbs;
        BOOLEAN  isPcm        = (eng->FormatTag != NUDDC_FMT_DSD_U32_BE &&
                                 eng->FormatTag != NUDDC_FMT_DSD_U32_LE) ? TRUE : FALSE;
        int32_t  lastL        = 0;
        int32_t  lastR        = 0;

        if (effUrbMs == 0U) {
            effUrbMs = 1U;
        }
        if (eng->PoolMaxUrbMs > 0U && effUrbMs > (uint32_t)eng->PoolMaxUrbMs) {
            effUrbMs = (uint32_t)eng->PoolMaxUrbMs;
        }
        /* effUrbMs is strictly power-of-two in {1,2,4,8,16} -> 16 >> poolIdx gives {16,8,4,2,1} with 0 DIVs */
        postrollUrbs = 16U >> NuddcUrbMsToPoolIndex(effUrbMs);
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

        /* Read last transmitted PCM frame ONCE at stop (0 cost on steady-state DPC hot path) */
        if (isPcm &&
            eng->LastOutEndedWithSilence == 0U &&
            eng->PrerollFramesRemaining == 0U &&
            eng->SubmittedFrameIndex > 0ULL) {
            if (PrevOwner == NUDDC_OWNER_ASIO && hdr != NULL) {
                uint32_t prodFlags = (uint32_t)ReadAcquire((volatile LONG*)&hdr->Producer.ProducerFlags);
                if ((prodFlags & NUDDC_PROD_FLAG_MUTE_REQUEST) == 0U) {
                    uint32_t       ringIdx = (uint32_t)((eng->SubmittedFrameIndex - 1ULL) & (uint64_t)eng->ActiveRingMask);
                    const int32_t* ringS32 = NUDDC_SHM_RING_FRAMES_S32(hdr);
                    lastL = ringS32[ringIdx * 2U];
                    lastR = ringS32[ringIdx * 2U + 1U];
                }
            } else if (PrevOwner == NUDDC_OWNER_WASAPI &&
                       DevCtx->Ks.BufferAttached != 0U &&
                       DevCtx->Ks.WaveRtKernelVa != NULL &&
                       DevCtx->Ks.BufferFrames > 0U) {
                uint32_t prevCur     = (DevCtx->Ks.SubmitRingCursorFrames > 0U)
                                     ? (DevCtx->Ks.SubmitRingCursorFrames - 1U)
                                     : (DevCtx->Ks.BufferFrames - 1U);
                int32_t  lastPair[2] = { 0, 0 };
                NuddcCopyRingFramesToDmaCold(
                    lastPair,
                    (const uint8_t*)DevCtx->Ks.WaveRtKernelVa,
                    DevCtx->Ks.BufferFrames,
                    prevCur,
                    1U,
                    DevCtx->Ks.FrameStrideBytes
                );
                lastL = lastPair[0];
                lastR = lastPair[1];
            }
        }

        eng->PostrollLastL = lastL;
        eng->PostrollLastR = lastR;
        if (isPcm && (lastL != 0 || lastR != 0) &&
            PrecomputedFadeFrames > 0U && PrecomputedFadeStepQ30 > 0U) {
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
    return doGraceful;
}

static __declspec(noinline) void
NuddcStreamStopClearPostrollLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    eng->DrainingPostroll            = 0U;
    eng->PostrollUrbsRemaining       = 0U;
    eng->PostrollFadeRemainingFrames = 0U;
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

static __declspec(noinline) void
NuddcStreamStopFlushPpmCacheLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    if (eng->Pacing.CaptureRemaining == 0U &&
        eng->Pacing.SeedVerifyPending == 0U &&
        eng->Pacing.FeedbackValidCount >= 64ULL) {
        NuddcStorePpmCacheLocked(DevCtx, eng->ActiveRateSlot, eng->Pacing.Rate16_48, FALSE);
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

static __declspec(noinline) void
NuddcStreamStopRestoreWasapiIdleLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    eng->SubmittedFrameIndex          = DevCtx->Ks.CompletedFrames;
    eng->SafeReadFrameIndex           = DevCtx->Ks.CompletedFrames;
    DevCtx->Ks.SubmitRingCursorFrames = DevCtx->Ks.PlayRingCursorFrames;
    NuddcKsPublishPosSnapLocked(DevCtx, FALSE);
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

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
    if (eng->ActiveTuning.TuningGeneration != Clamped->TuningGeneration) {
        KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
        return FALSE;
    }
    eng->ActiveTuning = *Clamped;
    NuddcRefreshEffectiveTelemLocked(eng);
    if (PublishToAsioShm) {
        NuddcPublishTuningToShmLocked(DevCtx, FALSE);
        if (AsioShmUrbOverride != 0U && DevCtx->Shm.ShmKernelVa != NULL) {
            NUDDC_SHM_HEADER* hdr = (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa;
            WriteNoFence((volatile LONG*)&hdr->Consumer.ActiveUrbMs, (LONG)AsioShmUrbOverride);
            if (AsioShmQueueOverride != 0U) {
                WriteNoFence((volatile LONG*)&hdr->Consumer.ActiveQueueCount, (LONG)AsioShmQueueOverride);
            }
            WriteRelease((volatile LONG*)&hdr->Consumer.ActiveTuningGen, (LONG)Clamped->TuningGeneration);
        }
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

    /*
     * Clock & active Alt selection:
     *   - Reprogram Clock Source 41 + IF 1 Alt 1 on resume or rate change.
     *   - On same-rate start, run fast CS_CLOCK_VALID check before selecting Alt 1
     *     (reprogramming cleanly if hardware clock unlocked, e.g. external input switch).
     */
    if (DevCtx->NeedsClockReprogramAfterResume ||
        DevCtx->HardwareClockRateHz != eng->SampleRateHz) {
        status = NuddcCtrlSetSampleRateAndSelectAlt(
            DevCtx,
            eng->SampleRateHz,
            &eng->ActiveAltCap,
            TRUE
        );
        if (!NT_SUCCESS(status)) {
            return status;
        }
        DevCtx->HardwareClockRateHz            = eng->SampleRateHz;
        DevCtx->NeedsClockReprogramAfterResume = FALSE;
        DevCtx->RateChangedSinceLastPlay       = 1U;
    } else {
        BOOLEAN clockValid = FALSE;
        status = NuddcCtrlVerifyClockValid(DevCtx, eng->SampleRateHz, &clockValid);
        if (!NT_SUCCESS(status) || !clockValid) {
            status = NuddcCtrlSetSampleRateAndSelectAlt(
                DevCtx,
                eng->SampleRateHz,
                &eng->ActiveAltCap,
                TRUE
            );
            if (!NT_SUCCESS(status)) {
                return status;
            }
            DevCtx->HardwareClockRateHz            = eng->SampleRateHz;
            DevCtx->NeedsClockReprogramAfterResume = FALSE;
            DevCtx->RateChangedSinceLastPlay       = 1U;
        } else if (DevCtx->CurrentAsAltSetting != eng->ActiveAltCap.AltSetting ||
                   DevCtx->OutIsochPipe == NULL ||
                   DevCtx->FbIsochPipe == NULL) {
            /* If STOP or SET_FORMAT left IF 1 in Zero-BW Alt 0, select active Alt 1 */
            status = NuddcCtrlSelectAsAltSetting(
                DevCtx,
                eng->ActiveAltCap.AltSetting,
                &eng->ActiveAltCap
            );
            if (!NT_SUCCESS(status)) {
                return status;
            }
        }
    }

    /* Ensure both USB pipe I/O targets are in Started state (return to Alt 0 on failure) */
    status = WdfIoTargetStart(WdfUsbTargetPipeGetIoTarget(DevCtx->OutIsochPipe));
    if (!NT_SUCCESS(status)) {
        goto FailReturnAlt0;
    }
    status = WdfIoTargetStart(WdfUsbTargetPipeGetIoTarget(DevCtx->FbIsochPipe));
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
            clamped.RateChangePrerollMs = snap.RequestedPrerollMs;
            if (owner == NUDDC_OWNER_WASAPI) {
                uint32_t effPacketMode = (uint32_t)snap.KsPacketMode;
                if (effPacketMode == 0U &&
                    snap.KsNotificationCount >= 2U &&
                    eng->SampleRateHz > 0U &&
                    snap.KsBufferFrames > 0U) {
                    uint32_t periodFrames  = snap.KsBufferFrames / snap.KsNotificationCount;
                    uint32_t periodMsRound = NuddcCalcWasapiPeriodMsRound(eng->SampleRateHz, periodFrames);
                    if (periodMsRound == 10U) {
                        effPacketMode = 1U;
                    }
                }
                NuddcKernelTuningApplyClampForWasapi(
                    &clamped,
                    eng->SampleRateHz,
                    snap.KsBufferFrames,
                    snap.KsNotificationCount,
                    effPacketMode
                );
                NuddcKernelTuningApplyZeroCopyStrideClamp(&clamped, snap.KsFrameStrideBytes);
            } else {
                NuddcKernelTuningApplyClamp(&clamped, eng->SampleRateHz);
            }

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

    if (NT_SUCCESS(status)) {
        NuddcStreamStartSeedFramesLocked(DevCtx, curFrame);
    }

    /* Establish running bias = 1 so drain event cannot fire prematurely */
    KeClearEvent(&eng->AllUrbsDrainedEvent);
    InterlockedExchange(&hot->DrainLine.TotalActiveUrbCount, 1);
    eng->RunningBiasActive = 1U;

    WriteRelease(&DevCtx->StreamState, NUDDC_STATE_RUNNING);
    if (hdr != NULL) {
        WriteRelease((volatile LONG*)&hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);
    }

    /* Launch 2 rotating Feedback IN URBs (EP 0x81, Sparse 1-pkt or contiguous phase-aligned) */
    for (i = 0U; i < NUDDC_FB_URB_SLOTS; ++i) {
        NUDDC_FB_SUBMIT_PLAN fbPlan;
        BOOLEAN              fbPrepared;

        if (ReadAcquire(&DevCtx->StreamState) != NUDDC_STATE_RUNNING) {
            BOOLEAN canTalk = (ReadAcquire(&DevCtx->HardwarePresent) != 0 &&
                               ReadAcquire(&DevCtx->DeviceInD0) != 0) ? TRUE : FALSE;
            NuddcStreamStopAndDrain(DevCtx, canTalk, FALSE, FALSE, FALSE);
            return STATUS_IO_DEVICE_ERROR;
        }

        fbPrepared = NuddcStreamStartPrepFbSlotLocked(DevCtx, i, &fbPlan);
        if (!fbPrepared) {
            BOOLEAN canTalk = (ReadAcquire(&DevCtx->HardwarePresent) != 0 &&
                               ReadAcquire(&DevCtx->DeviceInD0) != 0) ? TRUE : FALSE;
            NUDDC_LOG_ERR("Initial Feedback URB %u prepare failed", i);
            NuddcStreamStopAndDrain(DevCtx, canTalk, FALSE, FALSE, FALSE);
            return STATUS_IO_DEVICE_ERROR;
        }

        InterlockedIncrement(&hot->DrainLine.TotalActiveUrbCount);
        if (!NuddcDispatchPreparedFbSlot(&fbPlan, 0U)) {
            BOOLEAN canTalk;
            NuddcStreamStartRollbackFbSlotLocked(DevCtx, i);
            NuddcReleaseActiveUrbRef(hot);
            NUDDC_LOG_ERR("Initial Feedback URB %u submit failed", i);
            canTalk = (ReadAcquire(&DevCtx->HardwarePresent) != 0 &&
                       ReadAcquire(&DevCtx->DeviceInD0) != 0) ? TRUE : FALSE;
            NuddcStreamStopAndDrain(DevCtx, canTalk, FALSE, FALSE, FALSE);
            return STATUS_IO_DEVICE_ERROR;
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
            BOOLEAN canTalk = (ReadAcquire(&DevCtx->HardwarePresent) != 0 &&
                               ReadAcquire(&DevCtx->DeviceInD0) != 0) ? TRUE : FALSE;
            NUDDC_LOG_ERR("Initial OUT URB batch prepare failed");
            NuddcStreamStopAndDrain(DevCtx, canTalk, FALSE, FALSE, FALSE);
            return STATUS_IO_DEVICE_ERROR;
        }

        /* Dispatch all reserved OUT slots FIRST outside SpinLock; roll back ALL remaining on fail */
        for (i = 0U; i < planCount; ++i) {
            BOOLEAN aborted        = (ReadAcquire(&DevCtx->StreamState) != NUDDC_STATE_RUNNING) ? TRUE : FALSE;
            BOOLEAN chainedInvalid = FALSE;
            BOOLEAN sent           = (!aborted) ? NuddcDispatchPreparedOutSlot(&plans[i], &chainedInvalid, 0U) : FALSE;

            if (!aborted && !sent && chainedInvalid && plans[i].UseChainedMdl != 0U) {
                sent = NuddcRetryChainedOutFallback(DevCtx, &plans[i]);
            }

            if (aborted || !sent) {
                BOOLEAN canTalk;
                NuddcStreamStartRollbackOutBatchLocked(DevCtx, hdr, plans, i, planCount, chainedInvalid);
                NuddcReleaseActiveUrbRefs(hot, planCount - i);

                NUDDC_LOG_ERR("Initial OUT URB %u dispatch failed/aborted (aborted=%u)",
                    i, (unsigned)aborted);
                canTalk = (ReadAcquire(&DevCtx->HardwarePresent) != 0 &&
                           ReadAcquire(&DevCtx->DeviceInD0) != 0) ? TRUE : FALSE;
                NuddcStreamStopAndDrain(DevCtx, canTalk, FALSE, FALSE, FALSE);
                return STATUS_IO_DEVICE_ERROR;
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

    if (DevCtx == NULL || DevCtx->Hot == NULL || FileObject == NULL) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    return NuddcStreamSetTelemetryLeaseLocked(DevCtx, FileObject, Enable);
}

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcStreamStopAndDrainInternal(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN ReturnToAlt0,
    _In_ BOOLEAN MarkErrorState,
    _In_ BOOLEAN GracefulPostroll,
    _In_ BOOLEAN KeepPoolsForReuse,
    _In_ BOOLEAN ForSuspend
)
{
    PNUDDC_HOT_RUNTIME   hot               = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng               = &hot->Engine;
    LONG                 prevOwner         = ReadAcquire(&DevCtx->ActiveStreamOwner);
    BOOLEAN              doGraceful        = FALSE;
    BOOLEAN              drainedNaturally  = FALSE;
    BOOLEAN              keepPools         = FALSE;
    uint32_t             postrollTimeoutMs = 60U;

    PAGED_CODE();

    /* 1. Pre-compute ~2 ms PCM C1 smoothstep fade length & Q30 step in PAGE, then transition to STOPPING under SpinLock */
    {
        uint32_t fadeFrames  = (eng->SampleRateHz > 0U) ? ((eng->SampleRateHz * 2U) / 1000U) : 0U;
        uint32_t fadeStepQ30 = 0U;
        uint32_t drainMs     = 0U;

        if (fadeFrames > 0U && fadeFrames < 16U) {
            fadeFrames = 16U;
        }
        if (fadeFrames > 0U) {
            fadeStepQ30 = NuddcSmoothstepCalcStepQ30(fadeFrames);
        }
        doGraceful = NuddcStreamStopBeginLocked(
            DevCtx,
            prevOwner,
            ReturnToAlt0,
            MarkErrorState,
            GracefulPostroll,
            ForSuspend,
            fadeFrames,
            fadeStepQ30,
            &drainMs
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
        NuddcStreamStopClearPostrollLocked(DevCtx);
    }

    /*
     * 4. Purge both USB pipe I/O targets and wait until 100% of in-flight URBs have completed
     *    (skipped completely when graceful post-roll drained all URBs naturally!).
     */
    if (!drainedNaturally) {
        if (DevCtx->OutIsochPipe != NULL) {
            WdfIoTargetPurge(
                WdfUsbTargetPipeGetIoTarget(DevCtx->OutIsochPipe),
                WdfIoTargetPurgeIoAndWait
            );
        }
        if (DevCtx->FbIsochPipe != NULL) {
            WdfIoTargetPurge(
                WdfUsbTargetPipeGetIoTarget(DevCtx->FbIsochPipe),
                WdfIoTargetPurgeIoAndWait
            );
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

    /* Flush final converged crystal ppm into cold DevCtx tail once on clean stop */
    if (!MarkErrorState && ReadAcquire(&DevCtx->HardwarePresent) != 0) {
        NuddcStreamStopFlushPpmCacheLocked(DevCtx);
    }

    /*
     * 5. Pool lifecycle (0 URBs in flight, BEFORE returning to Zero-Bandwidth Alt 0):
     *    - On clean STOP/PAUSE while attached in D0: retain pre-allocated <4 GB DMA/MDL/URB
     *      pools for instant same-rate reuse and immediately call WdfRequestReuse to detach
     *      every WDFREQUEST from the outgoing WDFUSBPIPE objects before Alt 0 tears them down.
     *    - On close, error, D0Exit, SurpriseRemoval, or ReleaseHardware: free 100% -> 0 KB.
     */
    keepPools = (KeepPoolsForReuse &&
                 !MarkErrorState &&
                 ReturnToAlt0 &&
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
    if (ReturnToAlt0 && DevCtx->AsOutInterface != NULL && DevCtx->CurrentAsAltSetting != 0U) {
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
        NuddcStreamStopRestoreWasapiIdleLocked(DevCtx);
    }
    WriteRelease(&DevCtx->ActiveStreamOwner, NUDDC_OWNER_NONE);
    if (prevOwner == NUDDC_OWNER_WASAPI) {
        NuddcStreamReclampIdleTuning(DevCtx, TRUE);
    }

    /* 9. Finalize stream state and wake waiting ASIO / WASAPI clients */
    {
        NUDDC_SHM_HEADER* asioHdr = (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa;
        if (ForSuspend && !MarkErrorState && DevCtx->Shm.StreamOwnerFile != NULL) {
            /* Park ASIO cleanly in SUSPENDED without signaling NotifyEvent until D0Entry */
            WriteRelease(&DevCtx->StreamState, NUDDC_STATE_SUSPENDED);
            if (asioHdr != NULL) {
                WriteRelease((volatile LONG*)&asioHdr->Consumer.StreamState, NUDDC_STATE_SUSPENDED);
            }
        } else if (MarkErrorState) {
            if (DevCtx->Shm.StreamOwnerFile != NULL || DevCtx->Ks.StreamOpen) {
                WriteRelease(&DevCtx->StreamState, NUDDC_STATE_ERROR);
                if (asioHdr != NULL) {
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
    }

    if (!ForSuspend && (prevOwner == NUDDC_OWNER_ASIO || MarkErrorState) && DevCtx->Shm.NotifyEvent != NULL) {
        KeSetEvent(DevCtx->Shm.NotifyEvent, IO_NO_INCREMENT, FALSE);
    }
    if (prevOwner == NUDDC_OWNER_WASAPI || MarkErrorState) {
        NuddcKsSignalAllNotifyEvents(DevCtx);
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
    PAGED_CODE();
    NuddcStreamStopAndDrainInternal(
        DevCtx,
        ReturnToAlt0,
        MarkErrorState,
        GracefulPostroll,
        KeepPoolsForReuse,
        FALSE
    );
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
        ReturnToAlt0,
        FALSE,
        FALSE,
        FALSE,
        TRUE
    );
}

/* =========================================================================
 * Live Tuning, Idle Reclamp & Telemetry Snapshot
 * Non-paged minimal SpinLock helpers + PAGE-resident PASSIVE_LEVEL bodies.
 * ========================================================================= */

typedef struct _NUDDC_LIVE_TUNING_COMMIT_OUT {
    PKEVENT WakeEvent;
    LONG    StreamState;
    uint8_t FbSparseActive;
    uint8_t FbSparseFallback;
    uint8_t ActiveZeroCopyAllowed;
    uint8_t ChainedMdlFallback;
    uint8_t PpmCacheHit;
    uint8_t CrystalLocked;
    uint8_t EffectiveActiveShiftK;
    uint8_t TelemLeaseActive;
} NUDDC_LIVE_TUNING_COMMIT_OUT;

#pragma optimize("s", on)
static __declspec(noinline) BOOLEAN
NuddcStreamLiveTuningCommitLocked(
    _In_    PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_    const NUDDC_LIVE_TUNING_SNAPSHOT* ExpectedSnap,
    _Inout_ NUDDC_TUNING_PARAMS* Updated,
    _In_    uint16_t NewRequestedPrerollMs,
    _In_    int64_t NewMaxRateDot16_48,
    _Out_   NUDDC_LIVE_TUNING_COMMIT_OUT* Out
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    LONG                 curStreamState;
    LONG                 curOwner;
    uint32_t             curRateHz;
    uint8_t              curWasapiBuf;
    uint8_t              curKsStride;
    uint32_t             prevEffUrbMs;
    uint32_t             prevEffQueue;
    uint32_t             prevEffK;
    uint32_t             prevFilterMode;
    uint32_t             prevAsioCpu;
    uint32_t             prevSimdMode;
    uint16_t             prevExtReq;
    uint16_t             newExtReq;
    KIRQL                oldIrql;

    RtlZeroMemory(Out, sizeof(*Out));
    Out->ActiveZeroCopyAllowed = 1U;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);

    curOwner       = ReadAcquire(&DevCtx->ActiveStreamOwner);
    curStreamState = ReadAcquire(&DevCtx->StreamState);
    curRateHz      = (eng->SampleRateHz != 0U) ? eng->SampleRateHz : 44100U;
    curWasapiBuf   = (curOwner == NUDDC_OWNER_WASAPI &&
                      DevCtx->Ks.BufferAttached != 0U &&
                      DevCtx->Ks.BufferFrames > 0U) ? 1U : 0U;
    curKsStride    = (DevCtx->Ks.BufferAttached != 0U && DevCtx->Ks.FrameStrideBytes != 0U)
                   ? DevCtx->Ks.FrameStrideBytes
                   : (uint8_t)NUDDC_FRAME_STRIDE_BYTES;

    if (eng->ActiveTuning.TuningGeneration != ExpectedSnap->ActiveTuning.TuningGeneration ||
        curStreamState != ExpectedSnap->StreamState ||
        eng->RequestedPrerollMs != ExpectedSnap->RequestedPrerollMs ||
        eng->ActiveTuning.ClampedFlags != ExpectedSnap->ActiveTuning.ClampedFlags ||
        curRateHz != ExpectedSnap->RateHz ||
        curWasapiBuf != ExpectedSnap->IsWasapiWithBuf ||
        (curWasapiBuf != 0U &&
         (DevCtx->Ks.BufferFrames != ExpectedSnap->KsBufferFrames ||
          DevCtx->Ks.NotificationCount != ExpectedSnap->KsNotificationCount ||
          NuddcKsIsPacketModeLocked(DevCtx) != ExpectedSnap->KsPacketMode ||
          curKsStride != ExpectedSnap->KsFrameStrideBytes)) ||
        eng->PoolAllocated != ExpectedSnap->PoolAllocated ||
        eng->PoolMaxUrbMs != ExpectedSnap->PoolMaxUrbMs ||
        eng->PoolOutSlots != ExpectedSnap->PoolOutSlots ||
        eng->PoolMaxFbUrbMs != ExpectedSnap->PoolMaxFbUrbMs) {
        KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
        return FALSE;
    }

    prevEffUrbMs   = eng->ActiveTuning.EffectiveUrbMs;
    prevEffQueue   = eng->ActiveTuning.EffectiveQueueCount;
    prevEffK       = eng->ActiveTuning.EffectiveIirShiftK;
    prevFilterMode = eng->ActiveTuning.FeedbackFilterMode;
    prevAsioCpu    = eng->ActiveTuning.TargetAsioCpuIndex;
    prevSimdMode   = eng->ActiveTuning.AsioSimdMode;
    prevExtReq     = (uint16_t)(eng->ActiveTuning.ExtFlags & NUDDC_EXT_REQ_LIVE_MASK);

    eng->RequestedPrerollMs   = NewRequestedPrerollMs;
    Updated->TuningGeneration = eng->ActiveTuning.TuningGeneration + 1U;
    Updated->ExtFlags         = (uint16_t)(Updated->ExtFlags & NUDDC_EXT_REQ_LIVE_MASK);
    newExtReq                 = Updated->ExtFlags;

    if (eng->ActiveTuning.StartMode == NUDDC_START_ASAP &&
        Updated->StartMode == NUDDC_START_EXPLICIT_FRAME) {
        eng->ExplicitFrameSeeded = 0U;
        eng->OutFrameEverSeeded  = 0U;
        eng->FbFrameSeeded       = 0U;
    }
    if (eng->ActiveTuning.FbPhaseAlign == 0U && Updated->FbPhaseAlign != 0U) {
        eng->FbFrameSeeded = 0U;
    }
    if (Updated->EffectiveUrbMs != prevEffUrbMs ||
        ((newExtReq ^ prevExtReq) & NUDDC_EXT_REQ_FB_SPARSE_1PKT) != 0U ||
        (eng->FbSparseActive != 0U &&
         (Updated->StartMode != NUDDC_START_EXPLICIT_FRAME ||
          Updated->FbPhaseAlign == 0U))) {
        eng->FbFrameSeeded          = 0U;
        eng->FbWindowMsAccum        = 0U;
        eng->FbWindowHasValid       = 0U;
        eng->FbContigConsecEmptyWin = 0U;
    }
    if ((prevExtReq & NUDDC_EXT_REQ_FB_SPARSE_1PKT) == 0U &&
        (newExtReq & NUDDC_EXT_REQ_FB_SPARSE_1PKT) != 0U) {
        eng->FbSparseFallbackLatched = 0U;
        eng->FbSparseConsecZeroLen   = 0U;
    }
    if ((newExtReq & NUDDC_EXT_REQ_FB_SPARSE_1PKT) == 0U ||
        Updated->StartMode != NUDDC_START_EXPLICIT_FRAME ||
        Updated->FbPhaseAlign == 0U) {
        eng->FbSparseActive = 0U;
    }
    if ((prevExtReq & NUDDC_EXT_REQ_CHAINED_MDL) == 0U &&
        (newExtReq & NUDDC_EXT_REQ_CHAINED_MDL) != 0U) {
        eng->ChainedMdlFallbackLatched = 0U;
    }

    if (curOwner == NUDDC_OWNER_ASIO && curStreamState == NUDDC_STATE_RUNNING) {
        if (Updated->EffectiveUrbMs > prevEffUrbMs) {
            eng->AsioUrbRampHoldCount = 64U;
        } else if (Updated->EffectiveUrbMs < prevEffUrbMs) {
            eng->AsioUrbRampHoldCount = 0U;
        }
    } else {
        eng->AsioUrbRampHoldCount = 0U;
    }

    eng->Pacing.CaptureFramesConfig = Updated->FeedbackCaptureFrames;
    eng->Pacing.MaxRateDot16_48     = NewMaxRateDot16_48;
    if (Updated->EffectiveIirShiftK != prevEffK ||
        Updated->FeedbackFilterMode != prevFilterMode) {
        NuddcPacingClearCrystalLock(&eng->Pacing);
        eng->Pacing.EffectiveActiveShiftK = (uint8_t)Updated->EffectiveIirShiftK;
    } else if (eng->Pacing.RateDot16_48 > NewMaxRateDot16_48) {
        eng->Pacing.RateDot16_48 = NewMaxRateDot16_48;
    } else if (eng->Pacing.RateDot16_48 < -NewMaxRateDot16_48) {
        eng->Pacing.RateDot16_48 = -NewMaxRateDot16_48;
    }

    eng->ActiveTuning          = *Updated;
    NuddcRefreshEffectiveTelemLocked(eng);
    Out->StreamState           = curStreamState;
    Out->FbSparseActive        = eng->FbSparseActive;
    Out->FbSparseFallback      = eng->FbSparseFallbackLatched;
    Out->ActiveZeroCopyAllowed = (curWasapiBuf != 0U && curKsStride != NUDDC_FRAME_STRIDE_BYTES) ? 0U : 1U;
    Out->ChainedMdlFallback    = eng->ChainedMdlFallbackLatched;
    Out->PpmCacheHit           = eng->PpmCacheHit;
    Out->CrystalLocked         = eng->Pacing.CrystalLocked;
    Out->EffectiveActiveShiftK = eng->Pacing.EffectiveActiveShiftK;
    Out->TelemLeaseActive      = (eng->TelemetryLeaseCount > 0U) ? 1U : 0U;

    NuddcPublishTuningToShmLocked(DevCtx, TRUE);

    if (curOwner == NUDDC_OWNER_ASIO &&
        curStreamState == NUDDC_STATE_RUNNING &&
        DevCtx->Shm.NotifyEvent != NULL &&
        (Updated->EffectiveUrbMs != prevEffUrbMs ||
         Updated->EffectiveQueueCount != prevEffQueue ||
         Updated->AsioSimdMode != prevSimdMode ||
         ((newExtReq ^ prevExtReq) & NUDDC_EXT_REQ_BATCH_MASK) != 0U ||
         Updated->TargetAsioCpuIndex != prevAsioCpu)) {
        Out->WakeEvent = DevCtx->Shm.NotifyEvent;
        ObReferenceObject(Out->WakeEvent);
        eng->LastNotifiedWriteIdx  = ~0ULL;
        eng->LastNotifiedThreshold = 0U;
    }

    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
    return TRUE;
}
#pragma optimize("", on)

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
        clamped = snap.ActiveTuning;
        clamped.RateChangePrerollMs = snap.RequestedPrerollMs;
        NuddcKernelTuningApplyClamp(&clamped, snap.RateHz);
        if (PublishToAsioShm &&
            DevCtx->Shm.FormatConfigured &&
            DevCtx->Shm.ConfiguredRateHz != 0U &&
            DevCtx->Shm.ConfiguredRateHz != snap.RateHz) {
            NUDDC_TUNING_PARAMS asioClamped = clamped;
            NuddcKernelTuningApplyClamp(&asioClamped, DevCtx->Shm.ConfiguredRateHz);
            asioUrbOverride   = asioClamped.EffectiveUrbMs;
            asioQueueOverride = asioClamped.EffectiveQueueCount;
        }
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

/* PAGE helper: compose ExtFlags (user request bits + live driver status bits) outside SpinLock */
_IRQL_requires_(PASSIVE_LEVEL)
static uint16_t
NuddcComposeExtStatusFlags(
    _In_ const NUDDC_TUNING_PARAMS* Tuning,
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

    return (uint16_t)(req | st);
}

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

    DECLARE_CONST_UNICODE_STRING(valName, L"PersistedTuningV1");

    PAGED_CODE();

    RtlZeroMemory(OutBlob, sizeof(*OutBlob));
    status = WdfRegistryQueryValue(
        Key,
        &valName,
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

    DECLARE_CONST_UNICODE_STRING(valName, L"PersistedTuningV1");

    PAGED_CODE();

    status = WdfRegistryAssignValue(
        Key,
        &valName,
        REG_BINARY,
        sizeof(copy),
        &copy
    );
    return NT_SUCCESS(status) ? TRUE : FALSE;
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
    WDFKEY                    hKey     = NULL;
    NUDDC_PERSISTED_TUNING_V1 blob;
    NUDDC_TUNING_PARAMS       loaded;
    uint16_t                  loadedPreroll = 0U;
    BOOLEAN                   loadedOk      = FALSE;
    NTSTATUS                  status;

    PAGED_CODE();

    if (DevCtx == NULL || DevCtx->Device == NULL || DevCtx->Hot == NULL) {
        return;
    }

    RtlZeroMemory(&blob, sizeof(blob));
    RtlZeroMemory(&loaded, sizeof(loaded));

    /* 1. Primary: driver-wide persistent state key (KMDF 1.25+, survives USB port swaps
     *    on iSerialNumber==0 units without stale earlier-port DEVICE blobs shadowing new saves) */
    status = WdfDriverOpenPersistentStateRegistryKey(
        WdfGetDriver(),
        KEY_READ,
        WDF_NO_OBJECT_ATTRIBUTES,
        &hKey
    );
    if (NT_SUCCESS(status)) {
        if (NuddcQueryPersistedBlobFromKey(hKey, &blob)) {
            RtlZeroMemory(&loaded, sizeof(loaded));
            if (NuddcTuningUnpackPersistedV1(&blob, sizeof(blob), 44100U, &loaded, &loadedPreroll) != 0) {
                loadedOk = TRUE;
            } else {
                NUDDC_LOG_WARN("Ignored invalid/corrupt PersistedTuningV1 in driver state key");
            }
        }
        WdfRegistryClose(hKey);
        hKey = NULL;
    }

    /* 2. Fallback 1: device instance hardware key (PLUGPLAY_REGKEY_DEVICE; seamless upgrade) */
    if (!loadedOk) {
        status = WdfDeviceOpenRegistryKey(
            DevCtx->Device,
            PLUGPLAY_REGKEY_DEVICE,
            KEY_READ,
            WDF_NO_OBJECT_ATTRIBUTES,
            &hKey
        );
        if (NT_SUCCESS(status)) {
            if (NuddcQueryPersistedBlobFromKey(hKey, &blob)) {
                RtlZeroMemory(&loaded, sizeof(loaded));
                if (NuddcTuningUnpackPersistedV1(&blob, sizeof(blob), 44100U, &loaded, &loadedPreroll) != 0) {
                    loadedOk = TRUE;
                } else {
                    NUDDC_LOG_WARN("Ignored invalid/corrupt PersistedTuningV1 in DEVICE key");
                }
            }
            WdfRegistryClose(hKey);
            hKey = NULL;
        }
    }

    /* 3. Fallback 2: driver software key (PLUGPLAY_REGKEY_DRIVER) */
    if (!loadedOk) {
        status = WdfDeviceOpenRegistryKey(
            DevCtx->Device,
            PLUGPLAY_REGKEY_DRIVER,
            KEY_READ,
            WDF_NO_OBJECT_ATTRIBUTES,
            &hKey
        );
        if (NT_SUCCESS(status)) {
            if (NuddcQueryPersistedBlobFromKey(hKey, &blob)) {
                RtlZeroMemory(&loaded, sizeof(loaded));
                if (NuddcTuningUnpackPersistedV1(&blob, sizeof(blob), 44100U, &loaded, &loadedPreroll) != 0) {
                    loadedOk = TRUE;
                } else {
                    NUDDC_LOG_WARN("Ignored invalid/corrupt PersistedTuningV1 in DRIVER key");
                }
            }
            WdfRegistryClose(hKey);
            hKey = NULL;
        }
    }

    if (loadedOk) {
        DevCtx->Hot->Engine.ActiveTuning       = loaded;
        DevCtx->Hot->Engine.RequestedPrerollMs = loadedPreroll;
        NuddcRefreshEffectiveTelemLocked(&DevCtx->Hot->Engine);
        NuddcTuningPackPersistedV1(&loaded, loadedPreroll, &DevCtx->LastPersistedBlob);
        DevCtx->HasPersistedBlob = TRUE;
        NUDDC_LOG_INFO("Loaded persisted tuning V1 (URB=%u Q=%u K=%u Simd=%u Preroll=%u Ext=0x%04X)",
            loaded.UrbMs, loaded.UrbQueueCount, loaded.FeedbackIirShiftK,
            loaded.AsioSimdMode, (unsigned)loadedPreroll, (unsigned)loaded.ExtFlags);
    } else {
        /*
         * Seed LastPersistedBlob from initial defaults when no persisted blob exists so
         * telemetry-only SET_TUNING_LIVE never writes PersistedTuningV1 or bumps boot Gen to 2.
         */
        NuddcTuningPackPersistedV1(
            &DevCtx->Hot->Engine.ActiveTuning,
            DevCtx->Hot->Engine.RequestedPrerollMs,
            &DevCtx->LastPersistedBlob
        );
        DevCtx->HasPersistedBlob = TRUE;
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcStreamPersistTuningIfChanged(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    NUDDC_LIVE_TUNING_SNAPSHOT snap;
    NUDDC_PERSISTED_TUNING_V1  blob;
    WDFKEY                     hKey = NULL;
    NTSTATUS                   status;
    BOOLEAN                    anySaved = FALSE;

    PAGED_CODE();

    if (DevCtx == NULL || DevCtx->Device == NULL || DevCtx->Hot == NULL) {
        return;
    }

    (void)KeWaitForSingleObject(&DevCtx->PersistLock, Executive, KernelMode, FALSE, NULL);

    /* Re-snapshot latest committed ActiveTuning under PersistLock so concurrent callers never regress */
    NuddcStreamLiveTuningSnapshotLocked(DevCtx, &snap);
    RtlZeroMemory(&blob, sizeof(blob));
    NuddcTuningPackPersistedV1(&snap.ActiveTuning, snap.RequestedPrerollMs, &blob);

    if (!DevCtx->HasPersistedBlob ||
        RtlCompareMemory(&DevCtx->LastPersistedBlob, &blob, sizeof(blob)) != sizeof(blob)) {
        /* 1. Primary device hardware key */
        status = WdfDeviceOpenRegistryKey(
            DevCtx->Device,
            PLUGPLAY_REGKEY_DEVICE,
            KEY_SET_VALUE,
            WDF_NO_OBJECT_ATTRIBUTES,
            &hKey
        );
        if (NT_SUCCESS(status)) {
            if (NuddcAssignPersistedBlobToKey(hKey, &blob)) {
                anySaved = TRUE;
            } else {
                NUDDC_LOG_WARN("WdfRegistryAssignValue(DEVICE\\PersistedTuningV1) failed");
            }
            WdfRegistryClose(hKey);
            hKey = NULL;
        } else {
            NUDDC_LOG_WARN("WdfDeviceOpenRegistryKey(DEVICE, KEY_SET_VALUE) failed: 0x%08X", status);
        }

        /* 2. Mirror to driver software key (PLUGPLAY_REGKEY_DRIVER) */
        status = WdfDeviceOpenRegistryKey(
            DevCtx->Device,
            PLUGPLAY_REGKEY_DRIVER,
            KEY_SET_VALUE,
            WDF_NO_OBJECT_ATTRIBUTES,
            &hKey
        );
        if (NT_SUCCESS(status)) {
            if (NuddcAssignPersistedBlobToKey(hKey, &blob)) {
                anySaved = TRUE;
            }
            WdfRegistryClose(hKey);
            hKey = NULL;
        }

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
            hKey = NULL;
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
    BOOLEAN                      explicitPreroll;
    BOOLEAN                      committed = FALSE;
    uint32_t                     attempt;

    PAGED_CODE();

    explicitPreroll = ((Requested->ExtFlags & NUDDC_EXT_REQ_PREROLL_EXPLICIT) != 0U) ? TRUE : FALSE;
    RtlZeroMemory(&updated, sizeof(updated));
    RtlZeroMemory(&commitOut, sizeof(commitOut));
    commitOut.ActiveZeroCopyAllowed = 1U;

    for (attempt = 0U; attempt < 16U; ++attempt) {
        NUDDC_LIVE_TUNING_SNAPSHOT snap;
        uint16_t                   reqPreroll;
        uint16_t                   newRequestedPreroll;

        NuddcStreamLiveTuningSnapshotLocked(DevCtx, &snap);

        RtlCopyMemory(&updated, Requested, sizeof(updated));
        updated.ExtFlags = (uint16_t)(updated.ExtFlags & NUDDC_EXT_REQ_LIVE_MASK);

        reqPreroll = updated.RateChangePrerollMs;
        if (reqPreroll > NUDDC_MAX_PREROLL_MS) {
            reqPreroll = (uint16_t)NUDDC_MAX_PREROLL_MS;
        }

        /* Preserve RequestedPrerollMs on GET_STATS RMW echoes while WASAPI Shared clamps preroll */
        if (explicitPreroll) {
            newRequestedPreroll = reqPreroll;
        } else if (snap.IsWasapiWithBuf != 0U &&
                   (snap.ActiveTuning.ClampedFlags & NUDDC_CLAMP_PREROLL_MS) != 0U &&
                   reqPreroll == snap.ActiveTuning.RateChangePrerollMs) {
            updated.RateChangePrerollMs = snap.RequestedPrerollMs;
            newRequestedPreroll         = snap.RequestedPrerollMs;
        } else {
            newRequestedPreroll = reqPreroll;
        }

        if (snap.IsWasapiWithBuf != 0U) {
            uint32_t effPacketMode = (uint32_t)snap.KsPacketMode;
            if (effPacketMode == 0U &&
                snap.KsNotificationCount >= 2U &&
                snap.RateHz > 0U &&
                snap.KsBufferFrames > 0U) {
                uint32_t periodFrames  = snap.KsBufferFrames / snap.KsNotificationCount;
                uint32_t periodMsRound = NuddcCalcWasapiPeriodMsRound(snap.RateHz, periodFrames);
                if (periodMsRound == 10U) {
                    effPacketMode = 1U;
                }
            }
            NuddcKernelTuningApplyClampForWasapi(
                &updated,
                snap.RateHz,
                snap.KsBufferFrames,
                snap.KsNotificationCount,
                effPacketMode
            );
            NuddcKernelTuningApplyZeroCopyStrideClamp(&updated, snap.KsFrameStrideBytes);
        } else {
            NuddcKernelTuningApplyClamp(&updated, snap.RateHz);
        }

        if (snap.PoolAllocated != 0U &&
            (snap.StreamState == NUDDC_STATE_RUNNING || snap.StreamState == NUDDC_STATE_STOPPING)) {
            if (snap.PoolMaxUrbMs > 0U && updated.EffectiveUrbMs > (uint32_t)snap.PoolMaxUrbMs) {
                updated.EffectiveUrbMs = (uint32_t)snap.PoolMaxUrbMs;
                updated.ClampedFlags  |= NUDDC_CLAMP_URB_MS;
            }
            if (snap.PoolOutSlots > 0U && updated.EffectiveQueueCount > (uint32_t)snap.PoolOutSlots) {
                updated.EffectiveQueueCount = (uint32_t)snap.PoolOutSlots;
                updated.ClampedFlags       |= NUDDC_CLAMP_QUEUE_COUNT;
            }
            if (snap.PoolMaxFbUrbMs > 0U && updated.EffectiveFbUrbMs > (uint32_t)snap.PoolMaxFbUrbMs) {
                updated.EffectiveFbUrbMs = (uint32_t)snap.PoolMaxFbUrbMs;
                updated.ClampedFlags    |= NUDDC_CLAMP_FB_URB_MS;
            }
            if (updated.PacingMode == NUDDC_PACING_INFRA_BLK16 && updated.EffectiveUrbMs < 16U) {
                updated.ClampedFlags |= NUDDC_CLAMP_PACING_MODE;
            }
        }

        {
            C_ASSERT(NUDDC_FB_SPARSE_STRIDE_MS == NUDDC_FB_WINDOW_DEDUP_MS);
            int64_t newMaxRateDot = NuddcPacingCalcMaxRateDot16_48(snap.RateHz, NUDDC_FB_WINDOW_DEDUP_MS);

            if (NuddcStreamLiveTuningCommitLocked(
                    DevCtx,
                    &snap,
                    &updated,
                    newRequestedPreroll,
                    newMaxRateDot,
                    &commitOut)) {
                committed = TRUE;
                break;
            }
        }
        YieldProcessor();
    }

    if (!committed) {
        NUDDC_LOG_WARN("NuddcStreamApplyLiveTuning CAS exhausted after 16 retries");
        RtlZeroMemory(EffectiveOut, sizeof(NUDDC_TUNING_PARAMS));
        return STATUS_RETRY;
    }

    /* Reflect live 16 ms Sparse FB stride on EffectiveFbUrbMs/ClampedFlags when active on wire */
    NuddcTuningApplySparseFbEffective(
        &updated,
        (commitOut.StreamState == NUDDC_STATE_RUNNING && commitOut.FbSparseActive != 0U) ? 1U : 0U
    );

    updated.ExtFlags = NuddcComposeExtStatusFlags(
        &updated,
        DevCtx->ChainedMdlsSupported,
        commitOut.StreamState,
        commitOut.FbSparseActive,
        commitOut.FbSparseFallback,
        commitOut.ActiveZeroCopyAllowed,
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

    RtlCopyMemory(EffectiveOut, &updated, sizeof(NUDDC_TUNING_PARAMS));
    return STATUS_SUCCESS;
}

typedef struct _NUDDC_STATS_RAW_SNAP {
    NUDDC_STREAM_ENGINE EngineCopy;
    uint32_t            StreamState;
    uint32_t            StreamOwner;
    uint8_t             ShmContig;
    uint8_t             ShmBelow4GB;
    uint8_t             KsAttached;
    uint8_t             KsContig;
    uint8_t             KsBelow4GB;
    uint8_t             KsNo64kSplit;
    uint8_t             KsFrameStrideBytes;
} NUDDC_STATS_RAW_SNAP;

/* Minimal SpinLock bulk snapshot: all 45-field unpacking executes in PAGE NuddcStreamGetStats */
static __declspec(noinline) void
NuddcStreamGetStatsSnapshotLocked(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_  BOOLEAN ResetInterval,
    _Out_ NUDDC_STATS_RAW_SNAP* Snap
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);

    RtlCopyMemory(&Snap->EngineCopy, eng, sizeof(NUDDC_STREAM_ENGINE));
    Snap->StreamState        = (uint32_t)ReadAcquire(&DevCtx->StreamState);
    Snap->StreamOwner        = (uint32_t)ReadAcquire(&DevCtx->ActiveStreamOwner);
    Snap->ShmContig          = DevCtx->Shm.ShmIsContiguous ? 1U : 0U;
    Snap->ShmBelow4GB        = DevCtx->Shm.ShmIsBelow4GB ? 1U : 0U;
    Snap->KsAttached         = DevCtx->Ks.BufferAttached;
    Snap->KsContig           = DevCtx->Ks.BufferIsContiguous;
    Snap->KsBelow4GB         = DevCtx->Ks.BufferIsBelow4GB;
    Snap->KsNo64kSplit       = DevCtx->Ks.BufferNo64kSplit;
    Snap->KsFrameStrideBytes = (DevCtx->Ks.BufferAttached != 0U && DevCtx->Ks.FrameStrideBytes != 0U)
                             ? DevCtx->Ks.FrameStrideBytes
                             : (uint8_t)NUDDC_FRAME_STRIDE_BYTES;

    if (ResetInterval) {
        eng->RingUnderrunCount     = 0U;
        eng->DroppedPacketCount    = 0U;
        eng->BadStartFrameCount    = 0U;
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
    NUDDC_STATS_RAW_SNAP        snap;
    const NUDDC_STREAM_ENGINE*  eng = &snap.EngineCopy;
    NUDDC_STATS_OUT             out;
    uint32_t                    dmaFlags = 0U;
    uint8_t                     fbSparseOnWire;
    uint8_t                     activeZeroCopyAllowed;

    PAGED_CODE();

    RtlZeroMemory(&out, sizeof(out));
    NuddcStreamGetStatsSnapshotLocked(DevCtx, ResetInterval, &snap);

    out.StreamState                = snap.StreamState;
    out.SampleRateHz               = eng->SampleRateHz;
    out.FormatTag                  = eng->FormatTag;
    out.StreamOwner                = snap.StreamOwner;
    out.TotalFramesSent            = eng->TotalFramesSent;
    out.TotalPacketsSent           = eng->TotalPacketsSent;
    out.RingUnderrunCount          = eng->RingUnderrunCount;
    out.DroppedPacketCount         = eng->DroppedPacketCount;
    out.BadStartFrameCount         = eng->BadStartFrameCount;
    out.LastUsbdStatus             = eng->LastUsbdStatus;
    out.FeedbackValidCount         = eng->Pacing.FeedbackValidCount;
    out.FeedbackInvalidCount       = eng->Pacing.FeedbackInvalidCount;
    out.FeedbackOutlierCount       = eng->Pacing.FeedbackOutlierCount;
    out.FeedbackSpikeRejectedCount = eng->Pacing.FeedbackSpikeRejectedCount;
    out.FbMin16_16                 = (eng->Pacing.FbMin16_16 == 0xFFFFFFFFU) ? 0U : eng->Pacing.FbMin16_16;
    out.FbMax16_16                 = eng->Pacing.FbMax16_16;
    out.FbLast16_16                = eng->Pacing.FbLast16_16;
    out.FbJitterMaxDelta16_16      = eng->Pacing.FbJitterMaxDelta16_16;
    out.FbSmoothed32_32            = eng->Pacing.Rate32_32;
    out.DpcCount                   = eng->DpcCount;
    out.DpcLastUs                  = eng->DpcLastUs;
    out.DpcMaxUs                   = eng->DpcMaxUs;
    out.DpcAvgUs_x100              = (eng->DpcIntervalCount > 0ULL)
                                   ? (uint32_t)(eng->DpcIntervalSumUs_x100 / eng->DpcIntervalCount)
                                   : 0U;
    out.LastDpcCpuCore             = eng->LastDpcCpuCore;
    out.CoreMigrationCount         = eng->CoreMigrationCount;
    out.Ep0DebugPollsSent          = 0U;
    out.ZeroCopyUrbCount           = eng->ZeroCopyUrbCount;
    out.CopyFallbackUrbCount       = eng->CopyFallbackUrbCount;

    fbSparseOnWire = (snap.StreamState == NUDDC_STATE_RUNNING && eng->FbSparseActive != 0U)
                   ? 1U : 0U;
    activeZeroCopyAllowed = (snap.StreamOwner == NUDDC_OWNER_WASAPI &&
                             snap.KsAttached != 0U &&
                             snap.KsFrameStrideBytes != NUDDC_FRAME_STRIDE_BYTES)
                          ? 0U : 1U;

    out.CurrentTuning = eng->ActiveTuning;
    if (activeZeroCopyAllowed == 0U) {
        NuddcTuningApplyZeroCopyStrideClamp(&out.CurrentTuning, snap.KsFrameStrideBytes);
    }
    NuddcTuningApplySparseFbEffective(&out.CurrentTuning, fbSparseOnWire);
    out.CurrentTuning.ExtFlags = NuddcComposeExtStatusFlags(
        &out.CurrentTuning,
        DevCtx->ChainedMdlsSupported,
        (LONG)snap.StreamState,
        eng->FbSparseActive,
        eng->FbSparseFallbackLatched,
        activeZeroCopyAllowed,
        eng->ChainedMdlFallbackLatched,
        eng->PpmCacheHit,
        eng->Pacing.CrystalLocked,
        eng->Pacing.EffectiveActiveShiftK,
        (eng->TelemetryLeaseCount > 0U) ? 1U : 0U
    );

    if (snap.ShmContig != 0U) {
        dmaFlags |= NUDDC_DMA_FLAG_SHM_CONTIGUOUS;
    }
    if (snap.ShmBelow4GB != 0U) {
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
    if (snap.KsAttached != 0U) {
        if (snap.KsContig != 0U) {
            dmaFlags |= NUDDC_DMA_FLAG_WASAPI_CONTIGUOUS;
        }
        if (snap.KsBelow4GB != 0U) {
            dmaFlags |= NUDDC_DMA_FLAG_WASAPI_BELOW_4GB;
        }
        if (snap.KsNo64kSplit != 0U) {
            dmaFlags |= NUDDC_DMA_FLAG_WASAPI_NO_64K_SPLIT;
        }
    }
    out.ContiguousDmaFlags = dmaFlags;

    RtlCopyMemory(OutStats, &out, sizeof(*OutStats));
}

/* Minimal non-paged SpinLock snapshot for additive PAGE IOCTL_NUDDC_GET_ASIO_INFO (0x808) */
static __declspec(noinline) void
NuddcStreamGetAsioInfoSnapshotLocked(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _Out_ NUDDC_ASIO_INFO_OUT*  OutInfo
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    NUDDC_SHM_HEADER*    hdr;
    LONG                 activeOwner;
    LONG                 streamState;
    uint32_t             flags = 0U;
    KIRQL                oldIrql;

    RtlZeroMemory(OutInfo, sizeof(*OutInfo));
    OutInfo->ActiveAsioCpuIndex = NUDDC_CPU_UNCHANGED;
    OutInfo->RequestedAsioCpu   = NUDDC_CPU_UNCHANGED;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);

    hdr         = (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa;
    activeOwner = ReadAcquire(&DevCtx->ActiveStreamOwner);
    streamState = ReadAcquire(&DevCtx->StreamState);

    OutInfo->RequestedAsioCpu = eng->ActiveTuning.TargetAsioCpuIndex;
    if (activeOwner == NUDDC_OWNER_ASIO && streamState == NUDDC_STATE_RUNNING) {
        OutInfo->EffectiveUrbMs      = eng->ActiveTuning.EffectiveUrbMs;
        OutInfo->EffectiveQueueCount = eng->ActiveTuning.EffectiveQueueCount;
    }

    if (hdr != NULL) {
        uint32_t prodFlags = (uint32_t)ReadAcquire((volatile LONG*)&hdr->Producer.ProducerFlags);
        flags |= NUDDC_ASIO_INFO_FLAG_SHM_MAPPED;
        if (hdr->Meta.SampleRateHz != 0U && hdr->Meta.AsioBufferFrames != 0U) {
            flags |= NUDDC_ASIO_INFO_FLAG_FORMAT_READY;
        }
        if (activeOwner == NUDDC_OWNER_ASIO) {
            flags |= NUDDC_ASIO_INFO_FLAG_ACTIVE_OWNER;
        }
        if ((prodFlags & NUDDC_PROD_FLAG_PRIMED) != 0U) {
            flags |= NUDDC_ASIO_INFO_FLAG_PRIMED;
        }
        if ((prodFlags & NUDDC_PROD_FLAG_WAITING) != 0U) {
            flags |= NUDDC_ASIO_INFO_FLAG_WAITING;
        }
        OutInfo->ActiveAsioCpuIndex    = (uint32_t)ReadAcquire((volatile LONG*)&hdr->Producer.ActiveAsioCpuIndex);
        OutInfo->AsioBufferFrames      = hdr->Meta.AsioBufferFrames;
        OutInfo->RingCapacityFrames    = hdr->Meta.RingCapacityFrames;
        OutInfo->SampleRateHz          = hdr->Meta.SampleRateHz;
        OutInfo->NotifyThresholdFrames = (uint32_t)ReadAcquire((volatile LONG*)&hdr->Producer.NotifyThreshold);
        OutInfo->RequestedSimdMode     = (uint32_t)ReadNoFence((volatile LONG*)&hdr->Consumer.RequestedSimdMode);
        OutInfo->ProducerBlocksDone    = (uint64_t)ReadAcquire64((volatile LONG64*)&hdr->Producer.ProducerBlocksDone);
    } else {
        OutInfo->RequestedSimdMode = NUDDC_SHM_PACK_ASIO_MODE(
            eng->ActiveTuning.AsioSimdMode,
            NUDDC_EXT_GET_BATCH_CODE(eng->ActiveTuning.ExtFlags)
        );
    }

    OutInfo->Flags = flags;
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamGetAsioInfo(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _Out_ NUDDC_ASIO_INFO_OUT*  OutInfo
)
{
    NUDDC_ASIO_INFO_OUT snap;

    PAGED_CODE();

    NuddcStreamGetAsioInfoSnapshotLocked(DevCtx, &snap);
    RtlCopyMemory(OutInfo, &snap, sizeof(*OutInfo));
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
