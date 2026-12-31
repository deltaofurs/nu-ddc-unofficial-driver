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

#ifdef __cplusplus
}
#endif
