/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * stream_logic.h - Pure, unit-testable Track A kernel stream logic helpers shared
 * by nuddc_drv.sys (C, KMDF) and user-mode CTest regression suites (C++):
 *   1. Rate-adaptive OUT/FB pool limits (352.8/384 kHz 8 ms x Q3 / <=4 ms x Q4)
 *   2. Exact 4 KB page-rounded OUT fallback DMA pool sizing (<= 64 KiB <= 384 kHz)
 *   3. SHM->Consumer CL 2 4-store TimingSeq seqlock publish & dirty-bit URB meta sync
 *   4. S3 D0Entry / StartWaveRtStream failure WaveRT wakeup predicates (Item 7)
 *   5. Async DPC NUDDC_STATE_ERROR PASSIVE_LEVEL power cleanup predicate (Item 8)
 *   6. Overflow-safe 64-bit ceil ms -> frames helper (352.8 kHz boundary QA)
 *   7. Idle SET_TUNING_LIVE rate resolution (prevents stale high-rate WASAPI clamp)
 *   8. Cold IOCTL_NUDDC_GET_ASIO_INFO (0x808) flag composition (incl. NO_MMCSS_ACTIVE)
 *   9. Stop-time PPM cache flush guard & cross-mode FB recovery reset (Item B1)
 *  10. Async DPC ERROR passive teardown, cross-owner isolation & residual clear (KA-2)
 */
#pragma once

#if defined(_MSC_VER) && !defined(_KERNEL_MODE)
#include <intrin.h>
#endif

#include "../include/nuddc_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef NUDDC_OUT_URB_SLOTS
#define NUDDC_OUT_URB_SLOTS 6U
#endif

#ifndef NUDDC_STREAM_FORCEINLINE
#if defined(_MSC_VER)
#define NUDDC_STREAM_FORCEINLINE static __forceinline
#else
#define NUDDC_STREAM_FORCEINLINE static __inline
#endif
#endif

#if defined(_MSC_VER)
#define NUDDC_SL_COMPILER_BARRIER() _ReadWriteBarrier()
#else
#define NUDDC_SL_COMPILER_BARRIER() __asm__ __volatile__("" ::: "memory")
#endif

NUDDC_STREAM_FORCEINLINE void NuddcSlWrite32NoFence(volatile uint32_t* dst, uint32_t val)
{
#ifdef _KERNEL_MODE
    WriteNoFence((volatile LONG*)dst, (LONG)val);
#else
    *dst = val;
#endif
}

NUDDC_STREAM_FORCEINLINE void NuddcSlWrite64NoFence(volatile uint64_t* dst, uint64_t val)
{
#ifdef _KERNEL_MODE
    WriteNoFence64((volatile LONG64*)dst, (LONG64)val);
#else
    *dst = val;
#endif
}

NUDDC_STREAM_FORCEINLINE void NuddcSlWrite32Release(volatile uint32_t* dst, uint32_t val)
{
#ifdef _KERNEL_MODE
    WriteRelease((volatile LONG*)dst, (LONG)val);
#else
    NUDDC_SL_COMPILER_BARRIER();
    *dst = val;
#endif
}

/*
 * Rate-based hard pool limits matching NuddcTuningApplyClamp:
 *   - <= 192 kHz     : maxUrbMs = 16, maxSlots = 6, maxFbMs = 16
 *   - 352.8 / 384 kHz: maxUrbMs =  8, maxSlots = 4, maxFbMs = 16
 *                      (4 slots guarantee glitch-free live 8ms x Q3 <-> 4ms x Q4 switches)
 *   - >= 705.6 kHz   : maxUrbMs =  1, maxSlots = 4, maxFbMs =  4
 */
static __inline void NuddcCalcRatePoolLimits(
    uint32_t sampleRateHz,
    uint32_t* outMaxUrbMs,
    uint32_t* outMaxSlots,
    uint32_t* outMaxFbMs)
{
    uint32_t maxUrbMs = NUDDC_MAX_URB_MS;
    uint32_t maxSlots = NUDDC_OUT_URB_SLOTS;
    uint32_t maxFbMs  = NUDDC_MAX_FB_URB_MS;

    if (sampleRateHz >= 705600U) {
        maxUrbMs = 1U;
        maxSlots = 4U;
        maxFbMs  = 4U;
    } else if (sampleRateHz >= 352800U) {
        maxUrbMs = 8U;
        maxSlots = 4U;
        maxFbMs  = 16U;
    }

    if (outMaxUrbMs != NULL) {
        *outMaxUrbMs = maxUrbMs;
    }
    if (outMaxSlots != NULL) {
        *outMaxSlots = maxSlots;
    }
    if (outMaxFbMs != NULL) {
        *outMaxFbMs = maxFbMs;
    }
}

/*
 * Compute 4 KB page-rounded per-slot OUT fallback DMA buffer bytes:
 *   +2% (+20,000 ppm, 4x the +/-0.5% FB sanity gate) + 16 frames headroom,
 *   clamped to endpoint hardware wMaxPacketSize ceiling, rounded up to 4096 B.
 *   - 352.8 kHz @ 8 ms (776 B maxPkt) -> 24,576 B (24 KiB <= 64 KiB)
 *   - 384.0 kHz @ 8 ms (776 B maxPkt) -> 28,672 B (28 KiB <= 64 KiB)
 *   - 192.0 kHz @ 16 ms (776 B maxPkt)-> 28,672 B (28 KiB <= 64 KiB)
 */
static __inline uint32_t NuddcCalcOutPoolBytes(
    uint32_t sampleRateHz,
    uint32_t maxUrbMs,
    uint32_t outMaxPktBytes)
{
    uint64_t maxFramesByRate;
    uint64_t maxFramesByHw;
    uint64_t neededFrames;
    uint64_t rawBytes;
    uint32_t outBytes;

    if (sampleRateHz == 0U) {
        sampleRateHz = 192000U;
    }
    if (maxUrbMs == 0U) {
        maxUrbMs = 1U;
    }
    if (outMaxPktBytes < NUDDC_FRAME_STRIDE_BYTES || outMaxPktBytes > 1024U) {
        outMaxPktBytes = 776U;
    }

    maxFramesByRate = (((uint64_t)sampleRateHz * (uint64_t)maxUrbMs * 102ULL) / 100000ULL) + 16ULL;
    maxFramesByHw   = (uint64_t)(maxUrbMs * 8U) * (uint64_t)(outMaxPktBytes / NUDDC_FRAME_STRIDE_BYTES);
    neededFrames    = (maxFramesByRate < maxFramesByHw) ? maxFramesByRate : maxFramesByHw;
    rawBytes        = neededFrames * (uint64_t)NUDDC_FRAME_STRIDE_BYTES;
    outBytes        = (uint32_t)((rawBytes + 4095ULL) & ~4095ULL);
    if (outBytes < 4096U) {
        outBytes = 4096U;
    }
    return outBytes;
}

/*
 * Exact 4-store TimingSeq seqlock publish to SHM->Consumer CL 2:
 *   1. TimingSeq = odd (tSeq + 1)
 *   2. _ReadWriteBarrier()
 *   3. PresentedFrames = presentedFrames
 *   4. LastDpcQpcTicks = qpcTicks
 *   5. TimingSeq = even (tSeq + 2, Release)
 * MUST execute strictly BEFORE KeMemoryBarrier() when coalesced into
 * NuddcPrepareOutSlotLocked (single CL 2 write burst).
 */
NUDDC_STREAM_FORCEINLINE uint32_t NuddcPublishTimingSeq4Store(
    NUDDC_SHM_HEADER* hdr,
    uint32_t* ioTimingSeq,
    uint64_t presentedFrames,
    uint64_t qpcTicks)
{
    uint32_t tSeq = *ioTimingSeq;
    uint32_t oddSeq;
    uint32_t evenSeq;

    tSeq   += (tSeq & 1U);
    oddSeq  = tSeq + 1U;
    evenSeq = tSeq + 2U;
#ifdef _KERNEL_MODE
    WriteNoFence((volatile LONG*)&hdr->Consumer.TimingSeq, (LONG)oddSeq);
    _ReadWriteBarrier();
    WriteNoFence64((volatile LONG64*)&hdr->Consumer.PresentedFrames, (LONG64)presentedFrames);
    WriteNoFence64((volatile LONG64*)&hdr->Consumer.LastDpcQpcTicks, (LONG64)qpcTicks);
    WriteRelease((volatile LONG*)&hdr->Consumer.TimingSeq, (LONG)evenSeq);
    *ioTimingSeq = evenSeq;
#else
    hdr->Consumer.TimingSeq = oddSeq;
    _ReadWriteBarrier();
    hdr->Consumer.PresentedFrames = presentedFrames;
    hdr->Consumer.LastDpcQpcTicks = qpcTicks;
    _ReadWriteBarrier();
    hdr->Consumer.TimingSeq = evenSeq;
    *ioTimingSeq = evenSeq;
#endif
    return evenSeq;
}

/*
 * Cold SHM->Consumer URB metadata refresh paired with 1-byte ShmUrbMetaDirty clear.
 * Invoked only when ShmUrbMetaDirty != 0 (0 SHM CL 2 reads in steady-state DPC).
 */
static __inline void NuddcSyncShmUrbMetaAndClearDirty(
    NUDDC_SHM_HEADER* hdr,
    uint32_t targetUrbMs,
    uint32_t effQueueCount,
    uint32_t tuningGen,
    uint8_t* ioDirty)
{
    if (hdr != NULL) {
#ifdef _KERNEL_MODE
        WriteNoFence((volatile LONG*)&hdr->Consumer.ActiveUrbMs, (LONG)targetUrbMs);
        WriteNoFence((volatile LONG*)&hdr->Consumer.ActiveQueueCount, (LONG)effQueueCount);
        WriteRelease((volatile LONG*)&hdr->Consumer.ActiveTuningGen, (LONG)tuningGen);
#else
        hdr->Consumer.ActiveUrbMs      = targetUrbMs;
        hdr->Consumer.ActiveQueueCount = effQueueCount;
        _ReadWriteBarrier();
        hdr->Consumer.ActiveTuningGen  = tuningGen;
#endif
    }
    if (ioDirty != NULL) {
        *ioDirty = 0U;
    }
}

/*
 * TA-T2-2: Pure branchless 6-slot SafeReadFrameIndex advance computation.
 * Advances *ioSafeReadFrameIndex monotonically to min(submittedFrameIndex, zcStartFrames[0..5])
 * and returns 1 (writing *outSafeRead) iff the frontier advanced, 0 otherwise.
 * Called strictly BEFORE opening odd TimingSeq so the odd..even seqlock window executes
 * zero function calls and zero Engine/ZcLine loads.
 */
NUDDC_STREAM_FORCEINLINE int NuddcComputeSafeReadAdvance(
    uint64_t       submittedFrameIndex,
    const uint64_t zcStartFrames[6],
    uint64_t*      ioSafeReadFrameIndex,
    uint64_t*      outSafeRead)
{
    uint64_t safeRead = submittedFrameIndex;
    uint64_t v;

    v = zcStartFrames[0]; if (v < safeRead) { safeRead = v; }
    v = zcStartFrames[1]; if (v < safeRead) { safeRead = v; }
    v = zcStartFrames[2]; if (v < safeRead) { safeRead = v; }
    v = zcStartFrames[3]; if (v < safeRead) { safeRead = v; }
    v = zcStartFrames[4]; if (v < safeRead) { safeRead = v; }
    v = zcStartFrames[5]; if (v < safeRead) { safeRead = v; }

    if (safeRead > *ioSafeReadFrameIndex) {
        *ioSafeReadFrameIndex = safeRead;
        *outSafeRead          = safeRead;
        return 1;
    }
    *outSafeRead = *ioSafeReadFrameIndex;
    return 0;
}

/*
 * TA-T2-2: Pure register-to-SHM atomic 5-tuple TimingSeq seqlock publish.
 * Caller computes SafeReadFrameIndex and preloads all tuple values strictly BEFORE
 * invoking this helper so the odd..even TimingSeq bracket performs ONLY SHM CL 2
 * stores (0 calls, 0 Engine/ZcLine loads) while keeping ReadFrameIndex,
 * SubmittedFrameIndex, XrunCount, PresentedFrames, and LastDpcQpcTicks atomic.
 */
NUDDC_STREAM_FORCEINLINE uint32_t NuddcPublishAsio5TupleTimingSeq(
    NUDDC_SHM_HEADER* hdr,
    uint32_t          prevSeq,
    int               writeSubIdx,
    uint64_t          subIdx,
    uint32_t          xrunCount,
    int               writeSafeRead,
    uint64_t          safeRead,
    int               writePresented,
    uint64_t          presentedFrames,
    uint64_t          qpcTicks)
{
    uint32_t oddSeq  = prevSeq + 1U;
    uint32_t evenSeq = prevSeq + 2U;

    NuddcSlWrite32NoFence(&hdr->Consumer.TimingSeq, oddSeq);
    NUDDC_SL_COMPILER_BARRIER();
    if (writeSubIdx != 0) {
        NuddcSlWrite64NoFence(&hdr->Consumer.SubmittedFrameIndex, subIdx);
    }
    NuddcSlWrite32NoFence(&hdr->Consumer.XrunCount, xrunCount);
    if (writeSafeRead != 0) {
        NuddcSlWrite64NoFence(&hdr->Consumer.ReadFrameIndex, safeRead);
    }
    if (writePresented != 0) {
        NuddcSlWrite64NoFence(&hdr->Consumer.PresentedFrames, presentedFrames);
        NuddcSlWrite64NoFence(&hdr->Consumer.LastDpcQpcTicks, qpcTicks);
    }
    NUDDC_SL_COMPILER_BARRIER();
    NuddcSlWrite32Release(&hdr->Consumer.TimingSeq, evenSeq);
    return evenSeq;
}

/*
 * TA-T1-1: Strict StreamState CAS match for NuddcStreamLiveTuningCommitLocked +
 * pool-ceiling clamp shared between ApplyLiveTuning and NuddcStreamStartPrepOutBatchLocked.
 */
static __inline int NuddcLiveTuningCasStateMatches(
    int32_t curStreamState,
    int32_t expectedStreamState)
{
    return (curStreamState == expectedStreamState) ? 1 : 0;
}

static __inline int NuddcClampTuningToPoolCeiling(
    NUDDC_TUNING_PARAMS* tuning,
    uint8_t poolAllocated,
    uint8_t poolMaxUrbMs,
    uint8_t poolOutSlots,
    uint8_t poolMaxFbUrbMs)
{
    int clamped = 0;

    if (tuning == NULL || poolAllocated == 0U) {
        return 0;
    }
    if (poolMaxUrbMs > 0U && tuning->EffectiveUrbMs > (uint32_t)poolMaxUrbMs) {
        tuning->EffectiveUrbMs = (uint32_t)poolMaxUrbMs;
        tuning->ClampedFlags  |= NUDDC_CLAMP_URB_MS;
        clamped = 1;
    }
    if (poolOutSlots > 0U && tuning->EffectiveQueueCount > (uint32_t)poolOutSlots) {
        tuning->EffectiveQueueCount = (uint32_t)poolOutSlots;
        tuning->ClampedFlags       |= NUDDC_CLAMP_QUEUE_COUNT;
        clamped = 1;
    }
    if (poolMaxFbUrbMs > 0U && tuning->EffectiveFbUrbMs > (uint32_t)poolMaxFbUrbMs) {
        tuning->EffectiveFbUrbMs = (uint32_t)poolMaxFbUrbMs;
        tuning->ClampedFlags    |= NUDDC_CLAMP_FB_URB_MS;
        clamped = 1;
    }
    if (tuning->PacingMode == NUDDC_PACING_INFRA_BLK16 && tuning->EffectiveUrbMs < 16U) {
        if ((tuning->ClampedFlags & NUDDC_CLAMP_PACING_MODE) == 0U) {
            tuning->ClampedFlags |= NUDDC_CLAMP_PACING_MODE;
            clamped = 1;
        }
    }
    return clamped;
}

/*
 * S3 D0Entry WaveRT abnormal resume wakeup predicate (Item 7 Path B):
 * Wake waiting WaveRT notification events ONLY when resuming from sleep with an
 * open WaveRT stream and HardwarePresent == 0 (missing hardware).
 * When HardwarePresent != 0 and UAC2 re-init failed (initSucceeded == 0), defer
 * wakeup strictly to child nuddc_ks.sys OnPowerResumeLocked() so m_ResumeFailed=1
 * is published BEFORE signaling WaveRT notification events.
 */
static __inline int NuddcShouldSignalWaveRtOnD0Resume(
    int isResume,
    int ksStreamOpen,
    int hwPresent,
    int initSucceeded)
{
    (void)initSucceeded;
    return (isResume != 0 && ksStreamOpen != 0 && hwPresent == 0) ? 1 : 0;
}

/*
 * StartWaveRtStream failure WaveRT wakeup predicate (Item 7 Path A):
 * Parent StartWaveRtStream MUST NEVER signal WaveRT notification events on start
 * failure; child OnPowerResumeLocked() publishes WriteRelease(&m_ResumeFailed, 1L)
 * first and then invokes NUDDC_KS_BUS_INTERFACE.SignalNotifyEvents explicitly.
 */
static __inline int NuddcShouldSignalWaveRtOnStartFail(
    int handleValid,
    int startSucceeded)
{
    (void)handleValid;
    (void)startSucceeded;
    return 0;
}

/*
 * Async DPC NUDDC_STATE_ERROR PASSIVE_LEVEL power-request cleanup predicate (Item 8):
 * Release PowerRequestSystemRequired ONLY when StreamState is STILL NUDDC_STATE_ERROR
 * (preventing races if a client already called STOP -> START before the work item ran),
 * PowerRequest exists, and SystemPowerRequestActive is currently active.
 */
static __inline int NuddcShouldClearPowerRequestOnErrorCleanup(
    int streamState,
    int hasPowerRequest,
    int systemPowerRequestActive)
{
    return (streamState == (int)NUDDC_STATE_ERROR &&
            hasPowerRequest != 0 &&
            systemPowerRequestActive != 0) ? 1 : 0;
}

/*
 * Overflow-safe 64-bit ceiling ms -> frames conversion:
 * Prevents truncation traps such as ((352800 / 1000) * 30) = 10560 (< 30.00 ms).
 */
static __inline uint32_t NuddcCalcFramesCeilFromMs(
    uint32_t sampleRateHz,
    uint32_t periodMs)
{
    if (sampleRateHz == 0U || periodMs == 0U) {
        return 0U;
    }
    return (uint32_t)((((uint64_t)sampleRateHz * (uint64_t)periodMs) + 999ULL) / 1000ULL);
}

/*
 * Resolve the effective sample rate used by SET_TUNING_LIVE / idle reclamp:
 *   - While a stream owner (ASIO or WASAPI) is active, use engSampleRateHz (fallback 44100).
 *   - While idle (NUDDC_OWNER_NONE), ignore any stale stopped WASAPI engSampleRateHz;
 *     use SpinLock-synchronized ASIO Shm.ConfiguredRateHz if configured, else 44100.
 */
static __inline uint32_t NuddcResolveIdleTuningRateHz(
    int activeOwner,
    uint32_t engSampleRateHz,
    int shmFormatConfigured,
    uint32_t shmConfiguredRateHz)
{
    if (activeOwner != (int)NUDDC_OWNER_NONE) {
        return (engSampleRateHz != 0U) ? engSampleRateHz : 44100U;
    }
    if (shmFormatConfigured != 0 && shmConfiguredRateHz != 0U) {
        return shmConfiguredRateHz;
    }
    return 44100U;
}

/*
 * Cold IOCTL_NUDDC_GET_ASIO_INFO (0x808) flag composer (including bit 3 -> bit 5
 * forwarding for live opt-in dedicated-core NO-MMCSS visibility; 0 hot-path cost).
 */
static __inline uint32_t NuddcComposeAsioInfoFlags(
    int shmMapped,
    uint32_t sampleRateHz,
    uint32_t asioBufFrames,
    int activeOwner,
    uint32_t prodFlags)
{
    uint32_t flags = 0U;

    if (shmMapped != 0) {
        flags |= NUDDC_ASIO_INFO_FLAG_SHM_MAPPED;
        if (sampleRateHz != 0U && asioBufFrames != 0U) {
            flags |= NUDDC_ASIO_INFO_FLAG_FORMAT_READY;
        }
        if (activeOwner == (int)NUDDC_OWNER_ASIO) {
            flags |= NUDDC_ASIO_INFO_FLAG_ACTIVE_OWNER;
        }
        if ((prodFlags & NUDDC_PROD_FLAG_PRIMED) != 0U) {
            flags |= NUDDC_ASIO_INFO_FLAG_PRIMED;
        }
        if ((prodFlags & NUDDC_PROD_FLAG_WAITING) != 0U) {
            flags |= NUDDC_ASIO_INFO_FLAG_WAITING;
        }
        if ((prodFlags & NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE) != 0U) {
            flags |= NUDDC_ASIO_INFO_FLAG_NO_MMCSS_ACTIVE;
        }
    }
    return flags;
}

/*
 * Clear both cross-mode FB degradation counters once a genuinely valid in-band
 * feedback sample is committed by NuddcPacingUpdateFeedbackEx, so clean stop-time
 * PPM cache flush is never permanently suppressed after Sparse <-> Contiguous
 * mode transitions (while stopping immediately after fallback before a valid
 * sample still preserves the non-zero counter and refuses flush).
 */
NUDDC_STREAM_FORCEINLINE void
NuddcOnValidFeedbackCommitted(
    uint8_t* ioFbContigConsecEmptyWin,
    uint8_t* ioFbSparseConsecZeroLen
)
{
    if (ioFbContigConsecEmptyWin != NULL) {
        *ioFbContigConsecEmptyWin = 0U;
    }
    if (ioFbSparseConsecZeroLen != NULL) {
        *ioFbSparseConsecZeroLen = 0U;
    }
}

/*
 * Stop-time PPM cache flush guard (Item B1):
 * Flush converged crystal ppm into cold DevCtx cache ONLY on a clean normal stop
 * from NUDDC_STATE_RUNNING (never on S3 suspend, error stop, surprise removal,
 * uncaptured/unverified/rejected seed, < 64 valid FB ticks, or degraded FB state).
 */
static __inline int
NuddcShouldFlushPpmCacheOnStop(
    int32_t  prevStreamState,
    uint8_t  forSuspend,
    uint8_t  markErrorState,
    uint8_t  hardwarePresent,
    uint32_t captureRemaining,
    uint8_t  seedVerifyPending,
    uint8_t  seedRejected,
    uint64_t feedbackValidCount,
    uint32_t consecutiveFbErrors,
    uint8_t  fbContigConsecEmptyWin,
    uint8_t  fbSparseConsecZeroLen
)
{
    return (prevStreamState == NUDDC_STATE_RUNNING &&
            forSuspend == 0U &&
            markErrorState == 0U &&
            hardwarePresent != 0U &&
            captureRemaining == 0U &&
            seedVerifyPending == 0U &&
            seedRejected == 0U &&
            feedbackValidCount >= 64ULL &&
            consecutiveFbErrors == 0U &&
            fbContigConsecEmptyWin == 0U &&
            fbSparseConsecZeroLen == 0U) ? 1 : 0;
}

/*
 * KA-2: Idempotency guard for NuddcEvtErrorCleanupWorkItem.
 * Run full passive teardown under ControlLock ONLY iff StreamState == ERROR and
 * at least one runtime resource (ActiveStreamOwner, RunningBiasActive,
 * SystemPowerRequestActive, or attached-D0 active Isoch Alt > 0) is still held.
 */
static __inline int NuddcShouldRunErrorCleanupTeardown(
    int32_t streamState,
    int32_t activeStreamOwner,
    uint8_t runningBiasActive,
    uint8_t systemPowerRequestActive,
    uint8_t hardwarePresent,
    uint8_t deviceInD0,
    uint8_t currentAsAltSetting)
{
    return (streamState == (int32_t)NUDDC_STATE_ERROR &&
            (activeStreamOwner != (int32_t)NUDDC_OWNER_NONE ||
             runningBiasActive != 0U ||
             systemPowerRequestActive != 0U ||
             (hardwarePresent != 0U && deviceInD0 != 0U && currentAsAltSetting != 0U))) ? 1 : 0;
}

/*
 * KA-2 Cross-Owner Isolation predicates for NuddcStreamStopAndDrainInternal:
 *   - Write asioHdr->Consumer.StreamState = ERROR ONLY iff prevOwner == ASIO || hwGone.
 *   - Signal ASIO Shm.NotifyEvent ONLY iff !ForSuspend && (prevOwner == ASIO || (MarkErrorState && hwGone)).
 *   - Signal WASAPI WaveRT notify events ONLY iff prevOwner == WASAPI || (MarkErrorState && hwGone).
 */
static __inline int NuddcShouldMarkAsioShmErrorOnStop(
    int32_t prevOwner,
    uint8_t hwGone)
{
    return (prevOwner == (int32_t)NUDDC_OWNER_ASIO || hwGone != 0U) ? 1 : 0;
}

static __inline int NuddcShouldSignalAsioOnStop(
    uint8_t forSuspend,
    int32_t prevOwner,
    uint8_t markErrorState,
    uint8_t hwGone)
{
    return (forSuspend == 0U &&
            (prevOwner == (int32_t)NUDDC_OWNER_ASIO ||
             (markErrorState != 0U && hwGone != 0U))) ? 1 : 0;
}

static __inline int NuddcShouldSignalWaveRtOnStop(
    int32_t prevOwner,
    uint8_t markErrorState,
    uint8_t hwGone)
{
    return (prevOwner == (int32_t)NUDDC_OWNER_WASAPI ||
            (markErrorState != 0U && hwGone != 0U)) ? 1 : 0;
}

/*
 * KA-2 Residual ERROR clear on STOP / CLOSE (NuddcHandleStop, NuddcKsStopWaveRtStream,
 * NuddcKsCloseStreamLocked):
 * After NuddcEvtErrorCleanupWorkItem has already released ActiveStreamOwner to NONE,
 * a subsequent client STOP or WaveRT pin CLOSE while hardware is attached in D0
 * clears residual ERROR.
 */
static __inline int NuddcShouldClearResidualErrorOnStop(
    int32_t streamState,
    int32_t activeStreamOwner,
    uint8_t hardwarePresent,
    uint8_t deviceInD0)
{
    return (streamState == (int32_t)NUDDC_STATE_ERROR &&
            activeStreamOwner == (int32_t)NUDDC_OWNER_NONE &&
            hardwarePresent != 0U &&
            deviceInD0 != 0U) ? 1 : 0;
}

/*
 * KA-2 Cross-Owner Residual ERROR clear for ASIO IOCTL_NUDDC_STOP (NuddcHandleStop):
 * If an idle WASAPI pin called STOP or CLOSE first and cleared DevCtx->StreamState
 * without touching asioHdr, asioHdr->Consumer.StreamState may still hold ERROR.
 * Treat either DevCtx->StreamState == ERROR or asioShmStreamState == ERROR as
 * eligible residual error whenever ActiveStreamOwner == NONE on attached D0 HW.
 */
static __inline int NuddcShouldClearResidualErrorOnAsioStop(
    int32_t devStreamState,
    int32_t asioShmStreamState,
    int32_t activeStreamOwner,
    uint8_t hardwarePresent,
    uint8_t deviceInD0)
{
    return ((devStreamState == (int32_t)NUDDC_STATE_ERROR ||
             asioShmStreamState == (int32_t)NUDDC_STATE_ERROR) &&
            activeStreamOwner == (int32_t)NUDDC_OWNER_NONE &&
            hardwarePresent != 0U &&
            deviceInD0 != 0U) ? 1 : 0;
}

/*
 * KA-2 Resolved idle StreamState after clearing residual ERROR (shared by ASIO STOP,
 * WASAPI STOP, and WASAPI pin CLOSE):
 *   - ASIO handle open & formatted  -> READY
 *   - ASIO handle open, unformatted -> OPENED
 *   - No ASIO handle open           -> CLOSED
 */
static __inline int32_t NuddcResolveResidualClearedStreamState(
    uint8_t shmStreamOpen,
    uint8_t shmFormatConfigured)
{
    if (shmStreamOpen != 0U) {
        return (shmFormatConfigured != 0U)
            ? (int32_t)NUDDC_STATE_READY
            : (int32_t)NUDDC_STATE_OPENED;
    }
    return (int32_t)NUDDC_STATE_CLOSED;
}

/*
 * TA-F1a: Feedback IN error USBD_STATUS latch predicate (matches WDK
 * USBD_SUCCESS(s) == ((USBD_STATUS)(s) >= 0) / USBD_ERROR(s) == ((USBD_STATUS)(s) < 0)).
 * Latches non-success FB urbStatus into eng->LastUsbdStatus without clobbering
 * an existing fault code with USBD_STATUS_SUCCESS (0) or positive/pending codes.
 */
static __inline int NuddcShouldLatchFbUsbdStatus(
    int32_t fbUrbStatus)
{
    return (fbUrbStatus < 0) ? 1 : 0;
}

static __inline uint32_t NuddcLatchFbErrorUsbdStatus(
    uint32_t prevLastUsbdStatus,
    int32_t  fbUrbStatus)
{
    return (NuddcShouldLatchFbUsbdStatus(fbUrbStatus) != 0)
        ? (uint32_t)fbUrbStatus
        : prevLastUsbdStatus;
}

/*
 * R5-K2: Resolve stop-fade postroll URB duration from latched StopBegin value,
 * immune to concurrent SET_TUNING_LIVE --urb mutations during STOPPING.
 * Falls back to activeEffectiveUrbMs only when unlatched (0).
 */
static __inline uint32_t NuddcResolvePostrollUrbMs(
    uint8_t  latchedPostrollUrbMs,
    uint32_t activeEffectiveUrbMs)
{
    return (latchedPostrollUrbMs != 0U)
        ? (uint32_t)latchedPostrollUrbMs
        : activeEffectiveUrbMs;
}

/*
 * R5-K1: Fatal USB disconnect NTSTATUS classifier (pure-C mirror of WDK
 * STATUS_NO_SUCH_DEVICE / STATUS_PORT_DISCONNECTED /
 * STATUS_DEVICE_NOT_CONNECTED / STATUS_DEVICE_REMOVED).
 */
static __inline int NuddcIsFatalDisconnectNtStatus(
    int32_t ntStatus)
{
    switch ((uint32_t)ntStatus) {
    case 0xC00002B6U: /* STATUS_DEVICE_REMOVED */
    case 0xC000009DU: /* STATUS_DEVICE_NOT_CONNECTED */
    case 0xC000000EU: /* STATUS_NO_SUCH_DEVICE */
    case 0xC0000037U: /* STATUS_PORT_DISCONNECTED */
        return 1;
    default:
        return 0;
    }
}

/*
 * R5-K1: Centralized transient EP0 retry predicate for NuddcCtrlSendClassIf.
 * Retries ONLY on transient non-disconnect errors (ntStatus < 0 && !fatalDisconnect)
 * while HardwarePresent != 0 and retry budget (attempt < maxRetries) remains.
 */
static __inline int NuddcShouldRetryTransientEp0(
    int32_t  ntStatus,
    uint8_t  hwPresent,
    uint32_t attempt,
    uint32_t maxRetries)
{
    return (ntStatus < 0 &&
            attempt < maxRetries &&
            hwPresent != 0U &&
            NuddcIsFatalDisconnectNtStatus(ntStatus) == 0) ? 1 : 0;
}

/*
 * R5-K1: S3/S4 D0Entry resume UAC2 re-init retry predicate.
 * Post-sleep USB port settle lag can transiently surface STATUS_DEVICE_NOT_CONNECTED
 * while HardwarePresent == 1; retry failing initStatus up to maxRetries while present.
 */
static __inline int NuddcShouldRetryD0ResumeInit(
    int32_t  initStatus,
    uint8_t  hwPresent,
    uint32_t attempt,
    uint32_t maxRetries)
{
    return (initStatus < 0 &&
            attempt < maxRetries &&
            hwPresent != 0U) ? 1 : 0;
}

/*
 * R5-K1: S3/S4 D0Entry failure recovery predicate.
 * Never return initStatus failure from EvtDeviceD0Entry (triggers KMDF
 * WdfDeviceFailedNoRestart / Code 43 and breaks Path B WaveRT wakeup).
 * Request asynchronous KMDF restart (WdfDeviceFailedAttemptRestart) outside
 * ControlLock ONLY when resume re-init still fails after all retries while
 * HardwarePresent != 0 and the retry wait was not aborted by HwAbortEvent.
 */
static __inline int NuddcShouldRequestRestartOnD0ResumeFail(
    uint8_t isResume,
    uint8_t hwPresent,
    int32_t initStatus,
    uint8_t aborted)
{
    return (isResume != 0U &&
            hwPresent != 0U &&
            initStatus < 0 &&
            aborted == 0U) ? 1 : 0;
}

/*
 * R5-K3: Clock-lock poll fast-disconnect abort resolver for
 * NuddcCtrlSetSampleRateAndSelectAlt (200 ms poll loop).
 * Returns the exact fatal disconnect NTSTATUS when CS_CLOCK_VALID or
 * CS_SAM_FREQ readback reports disconnect (even before SurpriseRemoval clears
 * HardwarePresent), STATUS_DEVICE_REMOVED (0xC00002B6) if HardwarePresent == 0
 * or DeviceInD0 == 0, or STATUS_SUCCESS (0) to continue polling within budget.
 */
static __inline int32_t NuddcResolveClockLockPollAbortStatus(
    int32_t ntStatus,
    uint8_t hwPresent,
    uint8_t deviceInD0)
{
    if (NuddcIsFatalDisconnectNtStatus(ntStatus) != 0) {
        return ntStatus;
    }
    if (hwPresent == 0U || deviceInD0 == 0U) {
        return (int32_t)0xC00002B6U; /* STATUS_DEVICE_REMOVED */
    }
    return 0; /* STATUS_SUCCESS */
}

/*
 * B-2: Resolve effective WaveRT packet mode (0=Exclusive/Push, 1=Packet/Shared)
 * across all three NuddcKsIsPacketModeLocked return values:
 *   - 1U: confirmed SetWritePacket in current epoch -> 1U
 *   - 2U: conservative auto-packet (NotificationCount >= 2 before first SetWritePacket)
 *         -> 1U iff rounded periodMs < 20 ms (exact parity with NuddcTuningApplyClampForWasapiEx),
 *            0U for >= 20 ms Exclusive Event-Driven streams (preserves rate-change preroll)
 *   - 0U: Push / single-notification -> 0U (legacy 10 ms guard preserved if notif >= 2)
 */
static __inline uint32_t NuddcResolveWasapiEffPacketModeV2(
    uint32_t sampleRateHz,
    uint32_t bufferFrames,
    uint32_t notificationCount,
    uint32_t isPacketMode)
{
    if (isPacketMode == 1U) {
        return 1U;
    }
    if (notificationCount >= 2U && sampleRateHz > 0U && bufferFrames > 0U) {
        uint32_t periodFrames = bufferFrames / notificationCount;
        if (periodFrames > 0U) {
            uint32_t periodMsRound = (uint32_t)(
                (((uint64_t)periodFrames * 1000ULL) + (uint64_t)(sampleRateHz / 2U)) /
                (uint64_t)sampleRateHz
            );
            if (isPacketMode >= 2U) {
                return (periodMsRound < 20U) ? 1U : 0U;
            }
            if (periodMsRound == 10U) {
                return 1U;
            }
        }
    }
    return 0U;
}

/*
 * H-2: UAC2 control init baseline mask & error resolver (PAGE-only callers).
 *   - STATUS_IO_TIMEOUT (0xC00000B5) ALWAYS returns STATUS_IO_TIMEOUT (never an
 *     optional-control STALL).
 *   - On S3/S4 D0Entry resume (isResume != 0): fail ONLY for controls verified
 *     working at PrepareHardware (baselineMask bits), avoiding restart loops on
 *     devices with permanently unsupported/STALLing optional controls.
 *   - On PrepareHardware (isResume == 0): return first non-zero error so bounded
 *     retry runs before non-timeout STALL degradation.
 */
#define NUDDC_INIT_MASK_CX  0x01U
#define NUDDC_INIT_MASK_FU  0x02U

static __inline int32_t NuddcResolveCtrlInitStatus(
    int32_t cxErr,
    int32_t fuErr,
    uint8_t baselineMask,
    uint8_t isResume)
{
    const int32_t kIoTimeout = (int32_t)0xC00000B5U; /* STATUS_IO_TIMEOUT */

    if (cxErr == kIoTimeout || fuErr == kIoTimeout) {
        return kIoTimeout;
    }
    if (isResume != 0U) {
        if (cxErr < 0 && (baselineMask & NUDDC_INIT_MASK_CX) != 0U) {
            return cxErr;
        }
        if (fuErr < 0 && (baselineMask & NUDDC_INIT_MASK_FU) != 0U) {
            return fuErr;
        }
        return 0;
    }
    if (cxErr < 0) {
        return cxErr;
    }
    if (fuErr < 0) {
        return fuErr;
    }
    return 0;
}

/*
 * H-3: Re-seed Explicit OUT StartFrame without backward rewind into in-flight
 * Explicit slots and while clearing any trailing ASAP slots on the xHCI ring.
 * Uses signed 32-bit modular arithmetic for 49.7-day frame counter wraparound
 * and bounds stale >256 ms lead values back to busFloor.
 */
static __inline uint32_t NuddcCalcReseedOutStartFrame(
    uint32_t curBusFrame,
    uint32_t leadMargin,
    uint32_t consecBadStart,
    uint32_t asapClearance,
    uint8_t  outFrameEverSeeded,
    uint32_t prevNextOutStartFrame)
{
    uint32_t extra    = (consecBadStart >= 8U) ? 16U : (consecBadStart * 2U);
    uint32_t busFloor = curBusFrame + leadMargin + extra;
    uint32_t baseStart;

    if (outFrameEverSeeded != 0U) {
        int32_t ahead = (int32_t)(prevNextOutStartFrame - busFloor);
        baseStart = (ahead > 0 && ahead <= 256) ? prevNextOutStartFrame : busFloor;
    } else {
        baseStart = busFloor;
    }

    return baseStart + asapClearance + ((asapClearance > 0U) ? 2U : 0U);
}

/*
 * H-4: Resolve ActiveUrbMs / ActiveQueueCount values published to idle/active ASIO
 * SHM Consumer header so WASAPI WaveRT-clamped tuning NEVER overwrites mapped ASIO
 * SHM. Returns 1 and writes (*outUrbMs, *outQueue) when valid ASIO-clamped values
 * are available; returns 0 when activeOwner == WASAPI with no ASIO override (keep
 * existing SHM ActiveUrbMs / ActiveQueueCount intact).
 */
static __inline int NuddcResolveShmTuningPublishValues(
    int activeOwner,
    uint32_t effUrbMs,
    uint32_t effQueue,
    uint32_t asioUrbOverride,
    uint32_t asioQueueOverride,
    uint32_t* outUrbMs,
    uint32_t* outQueue)
{
    uint32_t urbMs;
    uint32_t queue;

    if (asioUrbOverride != 0U && asioQueueOverride != 0U) {
        urbMs = asioUrbOverride;
        queue = asioQueueOverride;
    } else if (activeOwner != (int)NUDDC_OWNER_WASAPI) {
        urbMs = effUrbMs;
        queue = effQueue;
    } else {
        return 0;
    }

    if (outUrbMs != NULL) {
        *outUrbMs = urbMs;
    }
    if (outQueue != NULL) {
        *outQueue = queue;
    }
    return 1;
}

/*
 * M-1: Feedback IN single-slot fallback & bounded peer replenishment policy.
 *   - When peerInUse == 0 && fbSparseActive == 0: force ASAP on surviving slot to
 *     break 0 ms lead Contiguous Explicit BAD_START_FRAME oscillation immediately.
 *   - When peerInUse == 0 && peerFailCount < maxPeerRetries: attempt peer replenish.
 */
#define NUDDC_FB_MAX_PEER_REPLENISH_RETRIES 4U

static __inline void NuddcResolveFbSingleSlotPolicy(
    uint8_t  peerInUse,
    uint8_t  fbSparseActive,
    uint8_t  errForceAsap,
    uint8_t  peerFailCount,
    uint8_t  maxPeerRetries,
    uint8_t* outSlotForceAsap,
    uint8_t* outTryReplenishPeer)
{
    uint8_t slotForceAsap = (errForceAsap != 0U) ? 1U : 0U;
    uint8_t tryReplenish  = 0U;

    if (peerInUse == 0U) {
        if (fbSparseActive == 0U) {
            slotForceAsap = 1U;
        }
        if (peerFailCount < maxPeerRetries) {
            tryReplenish = 1U;
        }
    }

    if (outSlotForceAsap != NULL) {
        *outSlotForceAsap = slotForceAsap;
    }
    if (outTryReplenishPeer != NULL) {
        *outTryReplenishPeer = tryReplenish;
    }
}

/*
 * M-2: Symmetric KA-2 WASAPI fault-latch predicate.
 * Latch DevCtx->Ks.StreamFaulted ONLY when the faulting stream owner is WASAPI.
 */
static __inline int NuddcShouldLatchWasapiFaultOnError(
    int32_t owner)
{
    return (owner == (int32_t)NUDDC_OWNER_WASAPI) ? 1 : 0;
}

/*
 * M-3: Extended stop wakeup predicates with start-failure rollback suppression
 * (NUDDC_STOP_FLAG_SUPPRESS_WAKE). Returns 0 unconditionally when suppressWake != 0
 * so FailStopAndDrain never fires premature WaveRT/ASIO notifications before child
 * OnPowerResumeLocked publishes m_ResumeFailed = 1 (Item 7 Path A).
 */
static __inline int NuddcShouldSignalAsioOnStopEx(
    uint8_t forSuspend,
    int32_t prevOwner,
    uint8_t markErrorState,
    uint8_t hwGone,
    uint8_t suppressWake)
{
    if (suppressWake != 0U) {
        return 0;
    }
    return NuddcShouldSignalAsioOnStop(forSuspend, prevOwner, markErrorState, hwGone);
}

static __inline int NuddcShouldSignalWaveRtOnStopEx(
    int32_t prevOwner,
    uint8_t markErrorState,
    uint8_t hwGone,
    uint8_t suppressWake)
{
    if (suppressWake != 0U) {
        return 0;
    }
    return NuddcShouldSignalWaveRtOnStop(prevOwner, markErrorState, hwGone);
}

#ifdef __cplusplus
}
#endif
