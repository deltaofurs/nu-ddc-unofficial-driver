// SPDX-License-Identifier: GPL-3.0-only
// WATERFALL NU-DDC Minimal ASIO 2.2 Driver
// Pro Audio MMCSS real-time worker thread, lock-free SHM sync, and live CPU affinity switching.

#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <emmintrin.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "nuddc_abi.h"
#include "interleave_simd.h"

#if defined(_MSC_VER)
#define NUDDC_FORCEINLINE __forceinline
#define NUDDC_NOINLINE    __declspec(noinline)
#else
#define NUDDC_FORCEINLINE inline
#define NUDDC_NOINLINE
#endif

#pragma warning(push)
#pragma warning(disable : 4100 4201 4996)
#include "asiosys.h"
#include "asio.h"
#pragma warning(pop)

namespace nuddc::asio {

// =========================================================================
// Tear-free 32-bit & 64-bit Acquire/Release Shared-Memory Access Helpers
// (Safe on both x64 and WoW64 32-bit x86 without 64-bit torn reads/writes)
// =========================================================================

// 1-instruction Win32 TEB ClientId.UniqueThread read (eliminates KERNEL32!GetCurrentThreadId
// IAT call from IASIO::outputReady() hot path on both x64 and 32-bit WoW64 x86).
NUDDC_FORCEINLINE DWORD ReadCurrentThreadIdFast() noexcept
{
#if defined(_M_X64)
    return static_cast<DWORD>(__readgsdword(0x48U));
#elif defined(_M_IX86)
    return static_cast<DWORD>(__readfsdword(0x24U));
#else
    return GetCurrentThreadId();
#endif
}

// Pure-integer cold /Os zero-fill (0-SIMD safe: uses rep stosq/stosd + byte tail,
// never UCRT AVX memset). Caller MUST pass only pure non-atomic POD byte ranges.
void ZeroBytesNoSimd(void* dst, size_t bytes) noexcept;

inline uint32_t ShmLoadAcquire32(volatile uint32_t* ptr) noexcept
{
    const uint32_t val = *ptr;
    std::atomic_thread_fence(std::memory_order_acquire);
    return val;
}

inline void ShmStoreRelease32(volatile uint32_t* ptr, uint32_t val) noexcept
{
    std::atomic_thread_fence(std::memory_order_release);
    *ptr = val;
}

// Full StoreLoad barrier executed against a thread-local stack word instead of
// shared memory (avoids cross-core MESI RFO lock traffic on SHM Page 0 and emits
// zero SSE2 mfence instructions on both x64 and 32-bit x86).
inline void ShmStoreLoadFenceStackLocal() noexcept
{
#if defined(_M_X64)
    __faststorefence(); // emits `lock or dword ptr [rsp], 0`
#else
    volatile long localFence = 0L;
    (void)_InterlockedOr(&localFence, 0L); // x86: 0 SSE2 mfence
#endif
    std::atomic_signal_fence(std::memory_order_seq_cst);
}

// Single-writer Dekker flag arming helper for Producer.ProducerFlags:
//   Invariant: while MmcssAudioThread is running, ONLY the audio worker thread writes
//   Producer.ProducerFlags (kernel only ReadAcquire's; start() writes before worker
//   resume; stop() writes only after worker join or on worker-thread self-exit).
//   Publishes (prev | flagBit) via plain Release store + stack-local StoreLoad fence,
//   eliminating LOCK OR on SHM Page 0 while preserving full Dekker ordering.
//   Returns the prior flags value before setting flagBit.
inline uint32_t ShmDekkerSetFlagLockless32(volatile uint32_t* flagsPtr,
                                           uint32_t flagBit) noexcept
{
    const uint32_t prev = *flagsPtr;
    ShmStoreRelease32(flagsPtr, prev | flagBit);
    ShmStoreLoadFenceStackLocal();
    return prev;
}

// Dynamic safety wait timeout (>= 250 ms or max(4, 2*batchMult) x blockMs, capped at 60 s).
inline DWORD CalcAsioWaitTimeoutMs(uint32_t blockMs, uint32_t batchMult) noexcept
{
    const uint64_t clampedBatch = (batchMult > 30000U)
        ? 30000ULL
        : ((batchMult >= 1U) ? static_cast<uint64_t>(batchMult) : 1ULL);
    const uint64_t mult = (clampedBatch * 2ULL > 4ULL) ? (clampedBatch * 2ULL) : 4ULL;
    const uint64_t scaled = static_cast<uint64_t>(blockMs) * mult;
    const uint64_t clamped = (scaled > 60000ULL) ? 60000ULL : scaled;
    return static_cast<DWORD>((clamped > 250ULL) ? clamped : 250ULL);
}

inline uint64_t ShmLoadAcquire64(volatile uint64_t* ptr) noexcept
{
#if defined(_M_X64)
    const uint64_t val = *ptr;
    std::atomic_thread_fence(std::memory_order_acquire);
    return val;
#else
    // Aligned 64-bit SSE2 load (movq) is guaranteed atomic on x86 (Intel SDM Vol. 3A 8.1.1)
    // and keeps the kernel-owned Consumer cache line in Shared state (no MESI invalidation
    // unlike lock cmpxchg8b). Direct register extraction eliminates stack temp bounce.
    std::atomic_signal_fence(std::memory_order_acquire);
    const __m128i vec = _mm_loadl_epi64(
        reinterpret_cast<const __m128i*>(const_cast<const uint64_t*>(ptr)));
    const uint32_t lo = static_cast<uint32_t>(_mm_cvtsi128_si32(vec));
    const uint32_t hi = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(vec, 4)));
    std::atomic_thread_fence(std::memory_order_acquire);
    return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
#endif
}

inline void ShmStoreRelaxed64(volatile uint64_t* ptr, uint64_t val) noexcept
{
#if defined(_M_X64)
    *ptr = val;
#else
    std::atomic_signal_fence(std::memory_order_release);
    const __m128i lo  = _mm_cvtsi32_si128(static_cast<int>(static_cast<uint32_t>(val)));
    const __m128i hi  = _mm_cvtsi32_si128(static_cast<int>(static_cast<uint32_t>(val >> 32)));
    const __m128i vec = _mm_unpacklo_epi32(lo, hi);
    _mm_storel_epi64(reinterpret_cast<__m128i*>(const_cast<uint64_t*>(ptr)), vec);
    std::atomic_signal_fence(std::memory_order_release);
#endif
}

inline void ShmStoreRelease64(volatile uint64_t* ptr, uint64_t val) noexcept
{
#if defined(_M_X64)
    std::atomic_thread_fence(std::memory_order_release);
    *ptr = val;
#else
    // On 32-bit x86 (SSE2 baseline, single-producer 8B-aligned WriteBack SHM),
    // an aligned 64-bit SSE2 store (movq) is guaranteed atomic (Intel SDM Vol. 3A 8.1.1)
    // and obeys x86-TSO store-store release ordering, eliminating two LOCK CMPXCHG8B
    // bus locks and stack temp bounce per ASIO buffer commit on 32-bit WoW64 hosts.
    std::atomic_thread_fence(std::memory_order_release);
    const __m128i lo  = _mm_cvtsi32_si128(static_cast<int>(static_cast<uint32_t>(val)));
    const __m128i hi  = _mm_cvtsi32_si128(static_cast<int>(static_cast<uint32_t>(val >> 32)));
    const __m128i vec = _mm_unpacklo_epi32(lo, hi);
    _mm_storel_epi64(reinterpret_cast<__m128i*>(const_cast<uint64_t*>(ptr)), vec);
    std::atomic_signal_fence(std::memory_order_release);
#endif
}

// =========================================================================
// High-Precision Timing / Sample Position Helpers
// =========================================================================

// Trivial POD snapshot (no default member initializers so hot callers avoid XMM pre-zeroing;
// TimingSnapshot{} still zero-initializes both fields when explicitly requested).
struct TimingSnapshot {
    uint64_t samplePosition;
    uint64_t systemTimeNs;
};

static_assert(std::is_trivial_v<TimingSnapshot>,
              "TimingSnapshot must remain trivial POD for zero-XMM / zero-STLF hot paths");

// Cached QueryPerformanceFrequency() result (queried once per process).
uint64_t GetCachedQpcFrequencyHz() noexcept;

// Overflow-safe QPC ticks -> nanoseconds conversion (safe for any qpcFrequencyHz).
uint64_t QpcTicksToNanoseconds(uint64_t qpcTicks, uint64_t qpcFrequencyHz) noexcept;

// Maximum QPC extrapolation window: 32 ms (= max(2 * activeUrbMs, 32) since NUDDC_MAX_URB_MS <= 16).
static_assert(NUDDC_MAX_URB_MS <= 16U,
              "kMaxExtrapolationMs assumes 2 * NUDDC_MAX_URB_MS <= 32 ms");
inline constexpr uint32_t kMaxExtrapolationMs         = 32U;
inline constexpr uint32_t kMaxExtrapolationTicks10MHz = kMaxExtrapolationMs * 10000U; // 320,000 ticks

// Bit-exact 32-bit 10 MHz QPC frame extrapolation fast path (0 __allmul / 0 __aulldiv on x86).
// Returns false (caller falls back to exact 64-bit ExtrapolateFramesNon10MHzCold) whenever:
//   clampedElapsedTicks > 320000 || sampleRateHz > 1000000 || (sampleRateHz % 100) != 0.
// Proof of zero 32-bit overflow:
//   ticks32 <= 320,000 and rate100 = sampleRateHz / 100 <= 10,000
//   => ticks32 * rate100 <= 3,200,000,000 <= UINT32_MAX (4,294,967,295).
//   And (ticks32 * rate100) / 100,000 == floor((ticks * sampleRateHz) / 10,000,000).
constexpr bool TryExtrapolateFrames10MHzU32(uint64_t clampedElapsedTicks,
                                            uint32_t sampleRateHz,
                                            uint32_t& outExtraFrames) noexcept
{
    if (clampedElapsedTicks > static_cast<uint64_t>(kMaxExtrapolationTicks10MHz) ||
        sampleRateHz > 1000000U ||
        (sampleRateHz % 100U) != 0U) {
        outExtraFrames = 0U;
        return false;
    }
    const uint32_t ticks32 = static_cast<uint32_t>(clampedElapsedTicks);
    const uint32_t rate100 = sampleRateHz / 100U;
    outExtraFrames = (ticks32 * rate100) / 100000U;
    return true;
}

// Assigns a 64-bit unsigned value to ASIO's ASIOSamples / ASIOTimeStamp representation.
inline void AssignAsioSamples(ASIOSamples& dst, uint64_t value) noexcept
{
#if NATIVE_INT64
    dst = static_cast<ASIOSamples>(value);
#else
    dst.hi = static_cast<ASIOUInt32>(value >> 32);
    dst.lo = static_cast<ASIOUInt32>(value & 0xFFFFFFFFULL);
#endif
}

inline void AssignAsioTimeStamp(ASIOTimeStamp& dst, uint64_t value) noexcept
{
#if NATIVE_INT64
    dst = static_cast<ASIOTimeStamp>(value);
#else
    dst.hi = static_cast<ASIOUInt32>(value >> 32);
    dst.lo = static_cast<ASIOUInt32>(value & 0xFFFFFFFFULL);
#endif
}

// =========================================================================
// Harmonic Sync Buffer Size Mapping & Batch Refill Hysteresis Helpers
// =========================================================================

constexpr uint32_t GetAutoPreferredBufferSizeForRate(uint32_t rateHz) noexcept
{
    // <= 48 kHz:      1024 frames (~21-23 ms, ~43-47 Hz worker wakeup, fits in 48 KB L1d).
    // 88.2..96 kHz:   2048 frames (~21-23 ms, ~43-47 Hz worker wakeup).
    // 176.4..384 kHz: 4096 frames (~23..10.7 ms, halves worker wakeups/IPIs at high rates).
    if (rateHz <= 48000U) {
        return 1024U;
    }
    if (rateHz <= 96000U) {
        return 2048U;
    }
    return 4096U;
}

constexpr uint32_t GetHarmonicPreferredBufferSizeForRate(uint32_t rateHz) noexcept
{
    // Exact integer multiples of USB HS 16ms/8ms/4ms OUT URBs AND multiples of 8 frames:
    //   44.1 kHz               -> 3528 (80 ms = 5 x 16 ms URB)
    //   88.2 / 176.4 / 352.8 k -> 7056 (80 / 40 / 20 ms = 5 x 16 / 8 / 4 ms URB)
    //   48 / 96 / 192 / 384 k  -> 3072 (64 / 32 / 16 / 8 ms = 4 / 2 / 1 / 2 x URB)
    if (rateHz == 44100U) {
        return 3528U;
    }
    if (rateHz == 88200U || rateHz == 176400U || rateHz == 352800U || rateHz == 705600U) {
        return 7056U;
    }
    return 3072U;
}

constexpr uint32_t GetHarmonicLongPreferredBufferSizeForRate(uint32_t rateHz) noexcept
{
    // Extended harmonic sync buffers (minimum worker wakeups with zero ASIO x URB beat):
    //   44.1 / 88.2 / 176.4 / 352.8 k -> 7056 (160 / 80 / 40 / 20 ms)
    //   48 / 96 / 192 / 384 k         -> 6144 (128 / 64 / 32 / 16 ms)
    if (rateHz == 44100U || rateHz == 88200U || rateHz == 176400U ||
        rateHz == 352800U || rateHz == 705600U) {
        return 7056U;
    }
    return 6144U;
}

constexpr bool IsRateAdaptivePreferredBufferRegValue(uint32_t regValue) noexcept
{
    // Valid fixed multiples of 8 in [64..8192] are rate-independent; sentinels
    // (0=Auto, 1=Harmonic, 2=Harmonic-Long) and invalid fallback values are rate-adaptive.
    if (regValue >= NUDDC_ASIO_MIN_BUFFER_FRAMES &&
        regValue <= NUDDC_ASIO_MAX_BUFFER_FRAMES &&
        (regValue % NUDDC_ASIO_BUFFER_GRANULARITY) == 0U) {
        return false;
    }
    return true;
}

constexpr uint32_t ResolvePreferredBufferFramesForRate(uint32_t regValue, uint32_t rateHz) noexcept
{
    if (regValue == NUDDC_PREF_BUF_HARMONIC) {
        return GetHarmonicPreferredBufferSizeForRate(rateHz);
    }
    if (regValue == NUDDC_PREF_BUF_HARMONIC_LONG) {
        return GetHarmonicLongPreferredBufferSizeForRate(rateHz);
    }
    if (!IsRateAdaptivePreferredBufferRegValue(regValue)) {
        return regValue;
    }
    return GetAutoPreferredBufferSizeForRate(rateHz);
}

// Pure decision helper: returns true iff setSampleRate() changed rates while a
// rate-adaptive preferred buffer mode is active, the host previously respected our
// preferred size (avoiding reset loops on hosts forcing explicit custom block sizes),
// and the new rate's recommended size differs from currentBufFrames.
constexpr bool ShouldRequestResetOnRateChange(uint32_t regValue,
                                              uint32_t oldRateHz,
                                              uint32_t newRateHz,
                                              uint32_t currentBufFrames,
                                              bool hostFollowedPreferred,
                                              uint32_t& outNewRecommended) noexcept
{
    outNewRecommended = ResolvePreferredBufferFramesForRate(regValue, newRateHz);
    if (!hostFollowedPreferred ||
        oldRateHz == 0U ||
        newRateHz == 0U ||
        oldRateHz == newRateHz ||
        currentBufFrames == 0U ||
        !IsRateAdaptivePreferredBufferRegValue(regValue)) {
        return false;
    }
    return outNewRecommended != currentBufFrames;
}

// Pure decision helper: returns true iff HKCU\Software\NuddcUnofficial\PreferredBufferFrames
// changed from prevRegValue -> curRegValue and resolves to a different buffer size than
// currentBufFrames for currentRateHz.
constexpr bool ShouldRequestResetOnPrefBufRegChange(uint32_t prevRegValue,
                                                    uint32_t curRegValue,
                                                    uint32_t currentRateHz,
                                                    uint32_t currentBufFrames,
                                                    uint32_t& outNewRecommended) noexcept
{
    outNewRecommended = ResolvePreferredBufferFramesForRate(curRegValue, currentRateHz);
    if (prevRegValue == curRegValue ||
        currentRateHz == 0U ||
        currentBufFrames == 0U) {
        return false;
    }
    return outNewRecommended != currentBufFrames;
}

constexpr uint32_t GetDefaultAsioUrbMsForRate(uint32_t rateHz) noexcept
{
    return (rateHz >= 705600U) ? 1U : ((rateHz >= 352800U) ? 8U : 16U);
}

constexpr uint32_t ClampAsioUrbMsForRate(uint32_t requestedUrbMs, uint32_t rateHz) noexcept
{
    uint32_t u = requestedUrbMs;
    if (u != 1U && u != 2U && u != 4U && u != 8U && u != 16U) {
        u = GetDefaultAsioUrbMsForRate(rateHz);
    }
    const uint32_t maxUrb = (rateHz >= 705600U) ? 1U : ((rateHz >= 352800U) ? 8U : 16U);
    return (u > maxUrb) ? maxUrb : u;
}

constexpr uint32_t ClampAsioQueueCountForRate(uint32_t requestedQueue,
                                              uint32_t rateHz,
                                              uint32_t effectiveUrbMs = 0U) noexcept
{
    uint32_t q = requestedQueue;
    if (q < NUDDC_MIN_QUEUE_COUNT || q > NUDDC_MAX_QUEUE_COUNT) {
        q = 3U;
    }
    const uint32_t maxQueue = (rateHz >= 705600U)
        ? 4U
        : ((rateHz >= 352800U) ? ((effectiveUrbMs >= 8U) ? 3U : 4U) : 6U);
    return (q > maxQueue) ? maxQueue : q;
}

constexpr bool ResolveAsioUrbAndQueueFromShm(uint32_t shmUrb,
                                             uint32_t shmQueue,
                                             uint32_t& outUrbMs,
                                             uint32_t& outQueueCount) noexcept
{
    if (shmUrb >= NUDDC_MIN_URB_MS && shmUrb <= NUDDC_MAX_URB_MS &&
        shmQueue >= NUDDC_MIN_QUEUE_COUNT && shmQueue <= NUDDC_MAX_QUEUE_COUNT) {
        outUrbMs      = shmUrb;
        outQueueCount = shmQueue;
        return true;
    }
    return false;
}

constexpr void ResolveAsioUrbAndQueueFromStats(const NUDDC_STATS_OUT& stats,
                                               uint32_t sampleRateHz,
                                               uint32_t& outUrbMs,
                                               uint32_t& outQueueCount) noexcept
{
    const bool trustKernelEff =
        (stats.StreamOwner != NUDDC_OWNER_WASAPI) &&
        (stats.SampleRateHz == sampleRateHz) &&
        ((stats.CurrentTuning.ClampedFlags & NUDDC_CLAMP_WAVERT_BUFFER) == 0U) &&
        (stats.CurrentTuning.EffectiveUrbMs >= NUDDC_MIN_URB_MS &&
         stats.CurrentTuning.EffectiveUrbMs <= NUDDC_MAX_URB_MS) &&
        (stats.CurrentTuning.EffectiveQueueCount >= NUDDC_MIN_QUEUE_COUNT &&
         stats.CurrentTuning.EffectiveQueueCount <= NUDDC_MAX_QUEUE_COUNT);

    if (trustKernelEff) {
        outUrbMs      = stats.CurrentTuning.EffectiveUrbMs;
        outQueueCount = stats.CurrentTuning.EffectiveQueueCount;
        return;
    }

    const uint32_t urbMs = ClampAsioUrbMsForRate(stats.CurrentTuning.UrbMs, sampleRateHz);
    outUrbMs             = urbMs;
    outQueueCount        = ClampAsioQueueCountForRate(stats.CurrentTuning.UrbQueueCount, sampleRateHz, urbMs);
}

constexpr uint32_t NormalizeAsioBatchMultiplier(uint32_t batchMultiplier) noexcept
{
    if (batchMultiplier >= 8U) {
        return 8U;
    }
    if (batchMultiplier >= 4U) {
        return 4U;
    }
    if (batchMultiplier >= 2U) {
        return 2U;
    }
    return 1U;
}

// Minimum USB in-flight safety floor (max(inFlightFrames, 2*urbFrames)) that
// NotifyThreshold / lowWaterMark must NEVER drop below regardless of batch multiplier.
inline uint32_t ComputeUsbSafetyFloorFrames(uint32_t activeUrbMs,
                                            uint32_t sampleRateHz,
                                            uint32_t activeQueueCount = 3U) noexcept
{
    const uint32_t effectiveQueue =
        (activeQueueCount == 0U)
            ? 3U
            : (std::min)((std::max)(activeQueueCount, static_cast<uint32_t>(NUDDC_MIN_QUEUE_COUNT)),
                         static_cast<uint32_t>(NUDDC_MAX_QUEUE_COUNT));
    const uint64_t urbFrames64 =
        (static_cast<uint64_t>(activeUrbMs) * static_cast<uint64_t>(sampleRateHz) + 999ULL) / 1000ULL + 8ULL;
    const uint64_t inFlightFrames64 =
        (static_cast<uint64_t>(activeUrbMs) *
         static_cast<uint64_t>(effectiveQueue) *
         static_cast<uint64_t>(sampleRateHz) + 999ULL) / 1000ULL + 16ULL;
    return static_cast<uint32_t>((std::max)(inFlightFrames64, urbFrames64 * 2ULL));
}

// Returns the largest power-of-2 batch multiplier in {1, 2, 4, 8} <= requestedBatch
// that fits cleanly within [baseLow, maxSafeFill] (i.e. baseLow + m * asioBufferFrames <= maxSafeFill).
// Ensures clean power-of-2 refill spans (e.g. 176.4 kHz / 7056 with requested 4x/8x snaps
// cleanly to 2x -> exact [5..5] zero-beat 80 ms refill instead of awkward odd 3x [7..8] beat).
inline uint32_t ComputeEffectiveAsioBatchMultiplier(uint32_t asioBufferFrames,
                                                    uint32_t activeUrbMs,
                                                    uint32_t sampleRateHz,
                                                    uint32_t ringCapacityFrames,
                                                    uint32_t activeQueueCount = 3U,
                                                    uint32_t requestedBatch   = 1U) noexcept
{
    const uint32_t reqBatch = NormalizeAsioBatchMultiplier(requestedBatch);
    if (ringCapacityFrames == 0U || asioBufferFrames == 0U || reqBatch <= 1U) {
        return 1U;
    }
    const uint64_t usbFloor64 = static_cast<uint64_t>(
        ComputeUsbSafetyFloorFrames(activeUrbMs, sampleRateHz, activeQueueCount));

    const uint32_t halfCap = (ringCapacityFrames / 2U) & ~7U;
    const uint32_t capMinusBuf =
        (ringCapacityFrames > asioBufferFrames)
            ? ((ringCapacityFrames - asioBufferFrames) & ~7U)
            : (ringCapacityFrames & ~7U);
    const uint32_t maxSafeFill =
        (halfCap > 0U) ? (std::min)(capMinusBuf, halfCap) : capMinusBuf;
    if (maxSafeFill == 0U) {
        return 1U;
    }

    const uint64_t buf64     = static_cast<uint64_t>(asioBufferFrames);
    const uint64_t baseLow64 = (std::max)(buf64, usbFloor64);
    for (uint32_t m = reqBatch; m > 1U; m >>= 1) {
        if (baseLow64 + buf64 * static_cast<uint64_t>(m) <= static_cast<uint64_t>(maxSafeFill)) {
            return m;
        }
    }
    return 1U;
}

// Computes target ring fill level and low-watermark NotifyThreshold shared between
// NuddcAsioDriver::start(), getLatencies(), and MmcssAudioThread::RunLoop().
// Kernel DPC fires NotifyEvent only when ringFill <= lowWaterMark, eliminating
// unnecessary per-URB wakeups on the audio worker core while keeping enough headroom for activeUrbMs,
// activeQueueCount, and snapped power-of-2 effective batchMultiplier (1/2/4/8).
inline uint32_t ComputeTargetRingFill(uint32_t asioBufferFrames,
                                      uint32_t activeUrbMs,
                                      uint32_t sampleRateHz,
                                      uint32_t ringCapacityFrames,
                                      uint32_t activeQueueCount = 3U,
                                      uint32_t batchMultiplier  = 1U) noexcept
{
    if (ringCapacityFrames == 0U || asioBufferFrames == 0U) {
        return 0U;
    }
    const uint32_t effBatch = ComputeEffectiveAsioBatchMultiplier(
        asioBufferFrames, activeUrbMs, sampleRateHz,
        ringCapacityFrames, activeQueueCount, batchMultiplier);
    const uint64_t usbFloor64 = static_cast<uint64_t>(
        ComputeUsbSafetyFloorFrames(activeUrbMs, sampleRateHz, activeQueueCount));

    const uint32_t halfCap = (ringCapacityFrames / 2U) & ~7U;
    const uint32_t capMinusBuf =
        (ringCapacityFrames > asioBufferFrames)
            ? ((ringCapacityFrames - asioBufferFrames) & ~7U)
            : (ringCapacityFrames & ~7U);
    const uint32_t maxSafeFill =
        (halfCap > 0U) ? (std::min)(capMinusBuf, halfCap) : capMinusBuf;
    if (maxSafeFill == 0U) {
        return (std::min)(asioBufferFrames, ringCapacityFrames);
    }

    // Base low-water floor covers max(asioBufferFrames, inFlightFrames, 2*urbFrames);
    // add snapped power-of-2 effBatch * asioBufferFrames of refill hysteresis, capped to ringCapacity / 2.
    const uint64_t buf64         = static_cast<uint64_t>(asioBufferFrames);
    const uint64_t baseLow64     = (std::max)(buf64, usbFloor64);
    const uint64_t rawDesired64  = baseLow64 + buf64 * static_cast<uint64_t>(effBatch);
    const uint64_t desiredFill64 = (rawDesired64 + 7ULL) & ~7ULL;
    return static_cast<uint32_t>((std::min)(desiredFill64, static_cast<uint64_t>(maxSafeFill)));
}

inline uint32_t ComputeNotifyLowWaterMark(uint32_t targetRingFill,
                                          uint32_t asioBufferFrames,
                                          uint32_t batchMultiplier      = 1U,
                                          uint32_t minSafetyFloorFrames = 0U) noexcept
{
    if (targetRingFill == 0U) {
        return 0U;
    }
    if (asioBufferFrames == 0U) {
        return targetRingFill - 1U;
    }
    uint32_t effBatch = NormalizeAsioBatchMultiplier(batchMultiplier);
    const uint32_t maxLow = (targetRingFill > asioBufferFrames)
        ? (targetRingFill - asioBufferFrames)
        : (targetRingFill - 1U);
    const uint32_t floorFrames = (std::max)(asioBufferFrames, minSafetyFloorFrames);
    while (effBatch > 1U) {
        const uint64_t span64 =
            static_cast<uint64_t>(asioBufferFrames) * static_cast<uint64_t>(effBatch);
        if (static_cast<uint64_t>(floorFrames) + span64 <= static_cast<uint64_t>(targetRingFill)) {
            break;
        }
        effBatch >>= 1;
    }
    if (effBatch == 1U) {
        return maxLow;
    }

    const uint64_t batchSpan64 =
        static_cast<uint64_t>(asioBufferFrames) * static_cast<uint64_t>(effBatch);
    uint32_t low = static_cast<uint32_t>(static_cast<uint64_t>(targetRingFill) - batchSpan64);
    if (low < floorFrames) {
        low = floorFrames;
    }
    if (low > maxLow) {
        low = maxLow;
    }
    return low;
}

struct RingWatermarks {
    uint32_t effBatchMult = 1U;
    uint32_t usbFloor     = 0U;
    uint32_t targetFill   = 0U;
    uint32_t lowWaterMark = 0U;
};

// Single-pass ring watermark computation (avoids redundant ComputeUsbSafetyFloorFrames
// and ComputeEffectiveAsioBatchMultiplier calls across start / getLatencies / RunLoop setup).
RingWatermarks ComputeRingWatermarks(uint32_t asioBufferFrames,
                                     uint32_t activeUrbMs,
                                     uint32_t sampleRateHz,
                                     uint32_t ringCapacityFrames,
                                     uint32_t activeQueueCount = 3U,
                                     uint32_t requestedBatch   = 1U) noexcept;

enum class CpuAffinityPlan : uint32_t {
    UnpinRestoreProcessMask = 0,
    HardPinAndCpuSet        = 1,
    CpuSetOnly              = 2,
    DisallowedByProcessMask = 3,
    OutOfRange              = 4,
};

struct CpuAffinityDecision {
    CpuAffinityPlan plan        = CpuAffinityPlan::OutOfRange;
    uint32_t        fallbackCpu = 0U;
};

inline uint32_t LowestAllowedCpuInMask(uint64_t procMask) noexcept
{
    if (procMask == 0ULL) {
        return 0U;
    }
#if defined(_M_X64)
    unsigned long idx = 0;
    if (_BitScanForward64(&idx, static_cast<unsigned __int64>(procMask)) != 0) {
        return static_cast<uint32_t>(idx);
    }
    return 0U;
#else
    unsigned long idx = 0;
    const unsigned long lo = static_cast<unsigned long>(procMask & 0xFFFFFFFFULL);
    if (lo != 0UL && _BitScanForward(&idx, lo) != 0) {
        return static_cast<uint32_t>(idx);
    }
    const unsigned long hi = static_cast<unsigned long>(procMask >> 32);
    if (hi != 0UL && _BitScanForward(&idx, hi) != 0) {
        return static_cast<uint32_t>(idx) + 32U;
    }
    return 0U;
#endif
}

// Pure decision helper for ApplyThreadCpuAffinity (testable without mutating real process
// affinity). Enforces honest reporting: when procMask is known and targetLogicalCpu < maskBits
// has (targetMask & procMask) == 0, NEVER fall through to SetThreadSelectedCpuSets (Windows 10
// intersects {target} with hard ProcessAffinityMask = empty and silently stays on procMask).
// Instead returns DisallowedByProcessMask with fallbackCpu set to currentCpu (if allowed in
// procMask on current thread) or the lowest set CPU bit in procMask.
inline CpuAffinityDecision ResolveThreadCpuAffinityDecision(
    uint32_t targetLogicalCpu,
    uint32_t cpuCount,
    bool hasProcMask,
    uint64_t procMask,
    uint32_t maskBits,
    bool isCurrentThread,
    uint32_t currentCpu) noexcept
{
    CpuAffinityDecision d{};
    const uint32_t cappedMaskBits = (maskBits > 64U) ? 64U : maskBits;

    if (targetLogicalCpu == NUDDC_CPU_UNCHANGED) {
        d.plan        = CpuAffinityPlan::UnpinRestoreProcessMask;
        d.fallbackCpu = currentCpu;
        return d;
    }

    if (targetLogicalCpu >= cpuCount) {
        d.plan        = CpuAffinityPlan::OutOfRange;
        d.fallbackCpu = currentCpu;
        return d;
    }

    if (hasProcMask && procMask != 0ULL && targetLogicalCpu < cappedMaskBits) {
        const uint64_t targetBit = (1ULL << targetLogicalCpu);
        if ((targetBit & procMask) == 0ULL) {
            d.plan = CpuAffinityPlan::DisallowedByProcessMask;
            if (isCurrentThread &&
                currentCpu < cappedMaskBits &&
                ((procMask & (1ULL << currentCpu)) != 0ULL)) {
                d.fallbackCpu = currentCpu;
            } else {
                d.fallbackCpu = LowestAllowedCpuInMask(procMask);
            }
            return d;
        }
        d.plan        = CpuAffinityPlan::HardPinAndCpuSet;
        d.fallbackCpu = targetLogicalCpu;
        return d;
    }

    // Use CPU Sets alone ONLY when targetLogicalCpu >= maskBits (e.g. >= 64 on x64)
    // or when GetProcessAffinityMask failed / returned 0 (e.g. multi-group process).
    d.plan        = CpuAffinityPlan::CpuSetOnly;
    d.fallbackCpu = targetLogicalCpu;
    return d;
}

// Pure helper for isolated-core host auto-follow:
// 1. When the host process is strictly hard-pinned to a single logical CPU in Group 0
//    (popcount(procMask) == 1 and bit index < min(maskBits, 64)), follow that exact CPU
//    so users with any isolated core number do not need to tune --asio-cpu manually.
// 2. A-4 (Dedicated-RT + Control-Core 2-bit split via ProcessDefaultCpuSets):
//    When procMask has >= 2 bits AND processDefaultCpuSetMask identifies the process's
//    default/control core(s), removing processDefaultCpuSetMask from procMask yields a
//    single dedicated RT core (exact 1-bit remainder). If baseTarget is outside procMask
//    (including Public Edition's default NUDDC_CPU_UNCHANGED) OR collides with the control
//    core, automatically follow that single dedicated RT core so the ASIO RT worker never
//    lands on the control core or fails NoMmcssDedicatedCore Guard #2.
// Otherwise preserve requestedCpu (or defaultCpu when UNCHANGED).
inline uint32_t ResolveAutoFollowTargetCpu(uint32_t requestedCpu,
                                           uint32_t defaultCpu,
                                           bool hasProcMask,
                                           uint64_t procMask,
                                           uint32_t maskBits,
                                           uint64_t processDefaultCpuSetMask) noexcept
{
    const uint32_t cappedMaskBits = (maskBits > 64U) ? 64U : maskBits;
    const uint64_t validMaskBits  = (cappedMaskBits >= 64U)
        ? ~0ULL
        : ((cappedMaskBits > 0U) ? ((1ULL << cappedMaskBits) - 1ULL) : 0ULL);
    if (hasProcMask &&
        procMask != 0ULL &&
        ((procMask & (procMask - 1ULL)) == 0ULL)) {
        const uint32_t singleCpu = LowestAllowedCpuInMask(procMask);
        if (singleCpu < cappedMaskBits) {
            return singleCpu;
        }
    }

    const uint32_t baseTarget = (requestedCpu == NUDDC_CPU_UNCHANGED) ? defaultCpu : requestedCpu;

    if (hasProcMask && procMask != 0ULL && processDefaultCpuSetMask != 0ULL) {
        const uint64_t cappedProc = procMask & validMaskBits;
        const uint64_t cappedDef  = processDefaultCpuSetMask & validMaskBits;
        const uint64_t dedicated  = cappedProc & ~cappedDef;
        if (dedicated != 0ULL && ((dedicated & (dedicated - 1ULL)) == 0ULL)) {
            const bool baseAllowedInProc =
                (baseTarget < cappedMaskBits) && ((cappedProc & (1ULL << baseTarget)) != 0ULL);
            const bool baseOnControlCore =
                (baseTarget < cappedMaskBits) && ((cappedDef & (1ULL << baseTarget)) != 0ULL);
            if (!baseAllowedInProc || baseOnControlCore) {
                return LowestAllowedCpuInMask(dedicated);
            }
        }
    }

    return baseTarget;
}

inline uint32_t ResolveAutoFollowTargetCpu(uint32_t requestedCpu,
                                           uint32_t defaultCpu,
                                           bool hasProcMask,
                                           uint64_t procMask,
                                           uint32_t maskBits) noexcept
{
    return ResolveAutoFollowTargetCpu(
        requestedCpu, defaultCpu, hasProcMask, procMask, maskBits, 0ULL);
}

// Strict equality check for HIGH / REALTIME process priority class.
// NEVER use '>=' comparison: BELOW_NORMAL (0x4000) and ABOVE_NORMAL (0x8000)
// have numerically larger Win32 constants than HIGH_PRIORITY_CLASS (0x80).
constexpr bool IsHighOrRealtimePriorityClass(DWORD priorityClass) noexcept
{
    return (priorityClass == HIGH_PRIORITY_CLASS) ||
           (priorityClass == REALTIME_PRIORITY_CLASS);
}

// Pure 5-guard gate for opt-in dedicated-core NO-MMCSS mode:
// Returns true ONLY when ALL 5 safety preconditions hold simultaneously.
constexpr bool ShouldUseDedicatedCoreNoMmcss(bool optIn,
                                             bool hardPinnedVerified,
                                             uint32_t cpuCountGroup0,
                                             DWORD priorityClass,
                                             bool memoryPinned,
                                             bool hardWsMinEnabled) noexcept
{
    return optIn &&
           hardPinnedVerified &&
           (cpuCountGroup0 >= 4U) &&
           IsHighOrRealtimePriorityClass(priorityClass) &&
           memoryPinned &&
           hardWsMinEnabled;
}

// Reads HKCU\<subKey>\NoMmcssDedicatedCore strictly as REG_DWORD == 1.
// Returns false on absence, 0, != 1, or non-DWORD types (REG_SZ / REG_QWORD).
inline bool QueryNoMmcssDedicatedCoreOptInFromSubKey(const wchar_t* subKey) noexcept
{
    if (subKey == nullptr || subKey[0] == L'\0') {
        return false;
    }
    DWORD regVal = 0U;
    DWORD cbData = sizeof(regVal);
    const LSTATUS status = RegGetValueW(HKEY_CURRENT_USER,
                                        subKey,
                                        L"NoMmcssDedicatedCore",
                                        RRF_RT_REG_DWORD,
                                        nullptr,
                                        &regVal,
                                        &cbData);
    return (status == ERROR_SUCCESS) && (regVal == 1U);
}

// Resolves effective target logical CPU for the ASIO worker thread using the live
// process affinity mask (single-core auto-follow, else requestedCpu or NUDDC_DEFAULT_ASIO_CPU).
uint32_t ResolveEffectiveAsioTargetCpu(uint32_t requestedCpu) noexcept;

// Returns true iff the current process has QUOTA_LIMITS_HARDWS_MIN_ENABLE active.
bool IsProcessHardWsMinEnabled() noexcept;

// Returns true iff targetCpu >= 2 && targetCpu < sizeof(DWORD_PTR)*8, the current thread's
// hard affinity mask is strictly (1 << targetCpu), and it is currently executing on targetCpu.
// Restores any non-matching prior thread affinity mask before returning false.
bool VerifyCurrentThreadHardPinnedToCpu(uint32_t targetCpu) noexcept;

// Applies hard SetThreadAffinityMask (process-mask-checked) paired with
// SetThreadSelectedCpuSets + SetThreadIdealProcessor. If procMask is known and
// targetLogicalCpu is explicitly excluded by procMask, refuses the silent-lie CPU Sets
// fallback, leaves thread affinity inside procMask, reports the actual allowed/current CPU
// in outAppliedCpu, and returns false. Falls back to CPU Sets alone only when
// targetLogicalCpu >= pointer-bit width (e.g. >= 64) or procMask is unavailable.
// Pass NUDDC_CPU_UNCHANGED to clear CPU Sets and restore the full process affinity mask.
bool ApplyThreadCpuAffinity(HANDLE thread,
                            uint32_t targetLogicalCpu,
                            uint32_t& outAppliedCpu) noexcept;

// =========================================================================
// User-Space Page Pinning & Playback-Scoped Process QoS Helpers
// =========================================================================

// Best-effort kernel32!PrefetchVirtualMemory wrapper (dynamic lookup, never fatal).
bool TryPrefetchVirtualRange(const void* addr, SIZE_T bytes) noexcept;

// Expands the current process working-set quota by addBytes and enables
// QUOTA_LIMITS_HARDWS_MIN_ENABLE via SetProcessWorkingSetSizeEx (soft max preserved,
// safe fallback to legacy SetProcessWorkingSetSize if Ex is unsupported/denied).
// Pass addBytes == 0 to enforce HARDWS_MIN on the current working-set floor without growing.
bool TryExpandProcessWorkingSet(SIZE_T addBytes) noexcept;

// Best-effort PrefetchVirtualMemory + VirtualLock with one automatic working-set expansion
// retry ONLY if VirtualLock fails with ERROR_WORKING_SET_QUOTA (never mutates host working-set
// policy or sets HARDWS_MIN_ENABLE when VirtualLock already succeeds within existing quota).
bool TryVirtualLockRangeWithQuotaFallback(void* addr,
                                          SIZE_T bytes,
                                          SIZE_T expandStepBytes) noexcept;

// Best-effort PrefetchVirtualMemory + VirtualLock with one automatic working-set expansion
// retry on ERROR_WORKING_SET_QUOTA. Never fails playback or modifies OS pagefile settings.
bool TryVirtualLockWithWsExpand(void* addr, SIZE_T bytes) noexcept;

// Persistent OS-page VirtualAlloc buffer that reserves a fixed 192 KB VA range up front
// (covering all 64..8192-frame stereo rates + anti-4K skew) and monotonically commits
// only delta pages as rates step upward across disposeBuffers() -> createBuffers() switches,
// eliminating cross-core VirtualFree TLB Shootdown IPIs while releasing VirtualLock on
// dispose and VirtualFree'ing on Shutdown().
class PersistentVaBuffer final {
public:
    static constexpr size_t kDefaultReserveBytes = static_cast<size_t>(192U) * 1024U;

    PersistentVaBuffer() noexcept;
    ~PersistentVaBuffer() noexcept;

    PersistentVaBuffer(const PersistentVaBuffer&) = delete;
    PersistentVaBuffer& operator=(const PersistentVaBuffer&) = delete;

    // Ensures at least activeBytes of committed, zeroed, best-effort VirtualLock'd memory.
    // Reuses the existing reserved VA without VirtualFree whenever activeBytes <= m_reservedBytes,
    // committing only the monotonic upward page delta when neededCommitBytes > m_committedBytes.
    bool Acquire(size_t activeBytes) noexcept;

    // Zeroes the active slice [0..m_activeBytes) using pure-integer stores (0-SIMD safe).
    void ZeroActive() noexcept;

    // Releases VirtualLock on the active slice and clears activeBytes while retaining
    // the reserved/committed backing VA for zero-TLB-shootdown reuse.
    void ReleaseActiveKeepVa() noexcept;

    // Releases VirtualLock and calls VirtualFree(MEM_RELEASE) on the backing VA.
    void ReleaseAndFree() noexcept;

    void*  Data() const noexcept           { return m_pod.base; }
    size_t ActiveBytes() const noexcept    { return m_pod.activeBytes; }
    size_t CommittedBytes() const noexcept { return m_pod.committedBytes; }
    size_t ReservedBytes() const noexcept  { return m_pod.reservedBytes; }
    bool   IsLocked() const noexcept       { return m_pod.locked; }

private:
    struct PodState {
        void*  base;
        size_t reservedBytes;
        size_t committedBytes;
        size_t activeBytes;
        bool   locked;
    };
    static_assert(std::is_trivial_v<PodState> && std::is_standard_layout_v<PodState>,
                  "PersistentVaBuffer::PodState must remain trivial standard-layout POD");

    PodState m_pod;
};

static_assert(
    PersistentVaBuffer::kDefaultReserveBytes >=
        (((static_cast<size_t>(NUDDC_ASIO_MAX_BUFFER_FRAMES) * sizeof(int32_t) * 4U + 256U) + 4095U) &
         ~static_cast<size_t>(4095U)),
    "PersistentVaBuffer::kDefaultReserveBytes must cover max 8192f stereo + 256B anti-4K skew");

struct ModuleCodeSpan {
    const void* base  = nullptr;
    size_t      bytes = 0U;
};

struct ModuleHotSections {
    static constexpr size_t kMaxSpans = 3U; // .text (required) + .rdata + .data (optional)
    ModuleCodeSpan spans[kMaxSpans]{};
    size_t         count = 0U;
};

// Pure PE32/PE32+ image parser: locates hot non-discardable sections (.text required at
// spans[0], plus optional .rdata and .data with a strict 4 KB page non-overlap guard;
// excludes .rsrc/.reloc/.pdata/.tls). Pass maxProbeBytes == 0 for a live HMODULE.
bool FindPeHotSectionsFromImage(const void* imageBase,
                                size_t maxProbeBytes,
                                ModuleHotSections& outSections) noexcept;

bool FindPeTextSectionFromImage(const void* imageBase,
                                size_t maxProbeBytes,
                                ModuleCodeSpan& outSpan) noexcept;

// Refcounted page-pin manager for a shared module's hot PE sections (.text + .rdata + .data).
// Windows VirtualLock/VirtualUnlock is NOT reference-counted per page; this guard serializes
// 0->1 pre-touch + VirtualLock and 1->0 symmetric VirtualUnlock (unlocking ONLY spans that
// succeeded VirtualLock) under an SRWLOCK.
class RefcountedCodePin final {
public:
    constexpr RefcountedCodePin() noexcept = default;
    RefcountedCodePin(const RefcountedCodePin&) = delete;
    RefcountedCodePin& operator=(const RefcountedCodePin&) = delete;

    // Acquires a pin reference for moduleBase's hot PE sections (.text required; .rdata/.data best-effort).
    // Returns true iff a pin reference was acquired (caller must pair with Release()).
    bool AcquireForModule(HMODULE moduleBase) noexcept;

    // Releases one pin reference previously acquired via AcquireForModule().
    void Release() noexcept;

    uint32_t GetRefCount() const noexcept;
    bool     IsPinned() const noexcept;
    size_t   GetPinnedBytes() const noexcept;
    size_t   GetPinnedSpanCount() const noexcept;

private:
    mutable SRWLOCK m_lock = SRWLOCK_INIT;
    ModuleCodeSpan  m_pinnedSpans[ModuleHotSections::kMaxSpans]{};
    size_t          m_pinnedCount      = 0U;
    size_t          m_totalPinnedBytes = 0U;
    uint32_t        m_refCount         = 0U;
};

// Process-global DLL hot-section code pin manager.
RefcountedCodePin& GetGlobalDllCodePin() noexcept;

// RAII 32 KiB RT worker stack page locker with 2-stage VirtualQuery safety validation
// (clamps upper bound strictly to StackBase with caller-page inclusion & anchor-page
// boundary guard; verifies contiguous MEM_COMMIT PAGE_READWRITE !PAGE_GUARD same
// AllocationBase before VirtualLock; unlocks explicitly after RunLoop() returns).
class ScopedRtStackLock final {
public:
    static constexpr size_t kDefaultStackLockBytes = static_cast<size_t>(32U) * 1024U;

    constexpr ScopedRtStackLock() noexcept = default;
    ~ScopedRtStackLock() noexcept;

    ScopedRtStackLock(const ScopedRtStackLock&) = delete;
    ScopedRtStackLock& operator=(const ScopedRtStackLock&) = delete;

    __declspec(noinline) bool LockCurrentThreadStackPages(
        size_t targetBytes = kDefaultStackLockBytes) noexcept;
    void Unlock() noexcept;

    bool        IsLocked() const noexcept    { return m_base != nullptr && m_bytes > 0U; }
    const void* LockedBase() const noexcept  { return m_base; }
    size_t      LockedBytes() const noexcept { return m_bytes; }

private:
    void*  m_base  = nullptr;
    size_t m_bytes = 0U;
};

// Idempotent RAII guard combining private-page object VirtualLock (`this`) and
// RefcountedCodePin (DLL `.text`) so track/rate switches across disposeBuffers() ->
// createBuffers() retain both pins with 0 PE re-parse / 0 VirtualUnlock churn while
// guaranteeing leak-free release on Shutdown(), device disconnect, or destruction.
class PersistentObjectAndCodePin final {
public:
    PersistentObjectAndCodePin() noexcept;
    explicit PersistentObjectAndCodePin(RefcountedCodePin& codePin) noexcept;
    ~PersistentObjectAndCodePin() noexcept;

    PersistentObjectAndCodePin(const PersistentObjectAndCodePin&) = delete;
    PersistentObjectAndCodePin& operator=(const PersistentObjectAndCodePin&) = delete;

    // Idempotent: pins objAddr[0..objBytes) and acquires one codePin ref if not already held.
    void Acquire(void* objAddr, size_t objBytes, HMODULE moduleBase) noexcept;

    // Idempotent: unlocks objAddr and releases codePin ref if held.
    void Release() noexcept;

    bool IsObjectLocked() const noexcept { return m_pod.objLocked; }
    bool IsCodePinned() const noexcept   { return m_pod.codePinned; }

private:
    struct PodState {
        RefcountedCodePin* codePin;
        void*              objAddr;
        size_t             objBytes;
        bool               objLocked;
        bool               codePinned;
    };
    static_assert(std::is_trivial_v<PodState> && std::is_standard_layout_v<PodState>,
                  "PersistentObjectAndCodePin::PodState must remain trivial standard-layout POD");

    PodState m_pod;
};

// Queries current process ProcessMemoryPriority (MEMORY_PRIORITY_*) via kernel32 dynamic lookup.
bool QueryCurrentProcessMemoryPriority(ULONG& outPriority) noexcept;

// Refcounted playback-scoped Process Power Throttling (HighQoS) & Memory Priority (NORMAL)
// manager with exact save-and-restore on stop (refCount 1 -> 0).
class PlaybackProcessQosManager final {
public:
    constexpr PlaybackProcessQosManager() noexcept = default;
    PlaybackProcessQosManager(const PlaybackProcessQosManager&) = delete;
    PlaybackProcessQosManager& operator=(const PlaybackProcessQosManager&) = delete;

    void     Acquire() noexcept;
    void     Release() noexcept;
    uint32_t GetRefCount() const noexcept;

private:
    mutable SRWLOCK m_lock                = SRWLOCK_INIT;
    uint32_t        m_refCount            = 0U;
    bool            m_powerThrottlingSet  = false;
    bool            m_memPrioritySaved    = false;
    bool            m_memPriorityModified = false;
    ULONG           m_savedMemPriority    = 5U; // MEMORY_PRIORITY_NORMAL
};

// Process-global playback-scoped QoS manager used by MmcssAudioThread::RunLoop().
PlaybackProcessQosManager& GetGlobalPlaybackProcessQos() noexcept;

// =========================================================================
// MMCSS Real-Time Audio Worker Thread
// =========================================================================

struct MmcssThreadConfig {
    using AsioMessageFn      = decltype(ASIOCallbacks::asioMessage);
    using UnexpectedStopFn   = void(*)(void* ctx, AsioMessageFn asioMessage) noexcept;
    using LatenciesChangedFn = void(*)(void* ctx, AsioMessageFn asioMessage) noexcept;
    using PrefBufCheckFn     = bool(*)(void* ctx) noexcept;
    using WorkerExitFinalFn  = void(*)(void* ctx) noexcept;

    // Hot-read steady-state fields packed strictly inside CL0 (<= 64 B on both x64 and x86):
    //   x64: shmHeader(8) + ringBase(8) + hNotifyEvent(8) + channelBuffers[2][2](32)
    //        + ringCapacityFrames(4) + asioBufferFrames(4) = 64 B exact.
    //   x86: 4 + 4 + 4 + 16 + 4 + 4 = 36 B.
    NUDDC_SHM_HEADER*  shmHeader;
    int32_t*           ringBase;
    HANDLE             hNotifyEvent;
    const int32_t*     channelBuffers[2][2];
    uint32_t           ringCapacityFrames;
    uint32_t           asioBufferFrames;

    // Warm callback / stream parameters (CL1 on x64, CL0 on x86).
    ASIOCallbacks      callbacks;
    uint32_t           sampleRateHz;
    uint32_t           initialUrbMs;
    uint32_t           initialQueueCount;
    bool               useTimeInfo;
    bool               notifyLatenciesChanged;

    // Cold setup / notification / lifecycle fields.
    StereoInterleaveFn interleaveFn;
    uint64_t           initialWriteFrameIndex;

    // Optional owner-provided hooks:
    // - onUnexpectedKernelStop: invoked when kernel leaves RUNNING unexpectedly while
    //   m_running was true; MUST dispatch kAsioResetRequest asynchronously and return immediately.
    // - onLatenciesChanged: invoked after live tuning alters effective URB/Queue/Batch latency
    //   when notifyLatenciesChanged is true; MUST dispatch kAsioLatenciesChanged asynchronously.
    // - onCheckPrefBufChange: invoked when ActiveTuningGen bumps or periodically (~1 Hz) after
    //   refill completes so HKCU PreferredBufferFrames updates can trigger async kAsioResetRequest.
    // - onWorkerExitFinal: invoked at the very end of ThreadEntryProc AFTER m_workerThreadId
    //   is cleared to 0 and AFTER every member access (safe point for deferred owner destroy).
    UnexpectedStopFn   onUnexpectedKernelStop;
    void*              unexpectedStopCtx;
    LatenciesChangedFn onLatenciesChanged;
    void*              latenciesChangedCtx;
    PrefBufCheckFn     onCheckPrefBufChange;
    void*              prefBufCheckCtx;
    WorkerExitFinalFn  onWorkerExitFinal;
    void*              workerExitCtx;
    // Optional owner-owned running flag published to true right BEFORE ResumeThread()
    // (after m_hThread / m_workerThreadId / m_running are live) and rolled back to false
    // on ResumeThread failure, eliminating startup races with first bufferSwitch().
    std::atomic<bool>* externalRunningFlag;

    // Dedicated-core NO-MMCSS opt-in (default OFF; active ONLY when all 5 safety guards pass).
    bool               noMmcssDedicatedCoreOptIn;
    bool               memoryPinned;
};

static_assert(std::is_trivial_v<MmcssThreadConfig>,
              "MmcssThreadConfig must remain trivial POD for single-pass ZeroBytesNoSimd");

static_assert(offsetof(MmcssThreadConfig, hNotifyEvent) + sizeof(HANDLE) <= 64U,
              "MmcssThreadConfig::hNotifyEvent must reside in CL0 (<= 64 B)");
static_assert(offsetof(MmcssThreadConfig, channelBuffers) +
                  sizeof(MmcssThreadConfig::channelBuffers) <= 64U,
              "MmcssThreadConfig::channelBuffers must reside in CL0 (<= 64 B)");
static_assert(offsetof(MmcssThreadConfig, asioBufferFrames) + sizeof(uint32_t) <= 64U,
              "MmcssThreadConfig steady-state hot fields must fit in CL0 (<= 64 B)");

#pragma warning(push)
#pragma warning(disable : 4324) // structure padded due to alignas(64) cache-line isolation
class MmcssAudioThread final {
public:
    MmcssAudioThread() noexcept;
    ~MmcssAudioThread() noexcept;

    MmcssAudioThread(const MmcssAudioThread&) = delete;
    MmcssAudioThread& operator=(const MmcssAudioThread&) = delete;

    bool Start(const MmcssThreadConfig& config) noexcept;
    void Stop() noexcept;
    void RequestAsyncStop() noexcept;
    void DetachCurrentThreadHandle() noexcept;

    NUDDC_FORCEINLINE bool IsRunning() const noexcept
    {
        return m_running.load(std::memory_order_acquire) && (m_pod.hThread != nullptr);
    }

    NUDDC_FORCEINLINE bool IsOnWorkerThread() const noexcept
    {
        const DWORD workerTid = m_workerThreadId.load(std::memory_order_acquire);
        return (workerTid != 0U) && (ReadCurrentThreadIdFast() == workerTid);
    }

    bool HasThreadHandle() const noexcept;
    bool HasActiveWorkerId() const noexcept;
    bool IsUsingNoMmcss() const noexcept;

    // Called from IASIO::outputReady(). When invoked on the audio callback thread during
    // bufferSwitch/bufferSwitchTimeInfo, immediately commits the active output block via
    // unchecked SIMD direct write + Release WriteFrameIndex store.
    NUDDC_FORCEINLINE void OnHostOutputReady() noexcept
    {
        if (!IsOnWorkerThread()) {
            return;
        }
        if (!m_pod.inBufferSwitch || m_pod.blockCommitted || !m_running.load(std::memory_order_acquire)) {
            return;
        }
        m_pod.blockCommitted = true;
        CommitBufferBlock(m_pod.pendingBufferIndex);
    }

    // Hot-path output-reference timing reader (0 XMM, 0 STLF, monotonic non-decreasing).
    // Caller ensures shmHeader stays mapped for the duration of the call.
    void ReadInterpolatedPositionInto(NUDDC_SHM_HEADER* shmHeader,
                                      uint32_t sampleRateHz,
                                      _Out_ TimingSnapshot& out) const noexcept;

    // Thin value-return compatibility wrapper (stripped by /OPT:REF in DLL; preserves unit tests).
    inline TimingSnapshot ReadInterpolatedPosition(NUDDC_SHM_HEADER* shmHeader,
                                                   uint32_t sampleRateHz) const noexcept
    {
        TimingSnapshot snap;
        ReadInterpolatedPositionInto(shmHeader, sampleRateHz, snap);
        return snap;
    }

    void ResetPositionTracking() noexcept;

    struct RunLoopLiveState {
        // Hot steady-state fields packed into the first 64B cache line (61B total).
        uint32_t lastTuningGen;
        uint32_t targetFill;
        uint32_t lowWaterMark;
        DWORD    waitTimeoutMs;
        uint32_t lastRequestedCpu;
        uint32_t currentAppliedCpu;
        uint64_t speedBits;
        uint64_t sampleRateBits;
        uint64_t nextPrefBufPollBlock;
        bool     latencyChangedPending;
        bool     tuningGenCheckPrefBuf;
        bool     hasPrefBufCheck;
        bool     callTimeInfo;

        // Cold live-tuning / polling state (only touched on ActiveTuningGen bump or 1 Hz poll).
        uint32_t prefBufPollBlockStride;
        uint32_t defaultQueueCount;
        uint32_t lastPackedAsioMode;
        uint32_t lastActiveUrbMs;
        uint32_t lastActiveQueueCount;
        uint32_t lastBatchMult;
        uint32_t effBatchMult;
        uint32_t lastNotifyThreshold;
        uint32_t blockMs;
        uint32_t baseProdFlags;
        uint64_t lastPrefBufPollTick;
    };

    static_assert(std::is_trivial_v<RunLoopLiveState>,
                  "RunLoopLiveState must remain trivial POD for single-pass ZeroBytesNoSimd");

    struct CacheLineOffsets {
        size_t cfg;
        size_t running;
        size_t workerThreadId;
        size_t inBufferSwitch;
        size_t blocksDone;
        size_t liveTuning;
        size_t asioTime;
        size_t lastReportedSamplePos;
    };
    static constexpr CacheLineOffsets GetCacheLineOffsets() noexcept;

private:
    static DWORD WINAPI ThreadEntryProc(LPVOID param) noexcept;
    NUDDC_NOINLINE uint64_t ResolveQpcFreqCold(const NUDDC_SHM_HEADER* shmHeader) const noexcept;
    NUDDC_NOINLINE void ReadNullShmPositionCold(uint64_t qpcFreq,
                                                _Out_ TimingSnapshot& out) const noexcept;
    NUDDC_NOINLINE static void ReadLegacyTimingSnapshotCold(NUDDC_SHM_HEADER* shmHeader,
                                                            _Out_ uint64_t& outPresented,
                                                            _Out_ uint64_t& outDpcQpc) noexcept;
    NUDDC_NOINLINE static uint64_t ReadNon10MHzTimingCold(uint64_t presented,
                                                          uint64_t dpcQpc,
                                                          uint64_t nowQpc,
                                                          uint64_t qpcFreq,
                                                          uint32_t sampleRateHz,
                                                          _Out_ uint64_t& outSystemTimeNs) noexcept;
    NUDDC_NOINLINE void InitRunLoopCold(uint32_t initReqCpu,
                                        uint32_t initTargetCpu,
                                        bool postMmcssApplied,
                                        uint32_t postMmcssCpu) noexcept;
    NUDDC_NOINLINE void SyncLiveTuningCold(uint32_t tuningGen) noexcept;
    NUDDC_NOINLINE void DispatchPostRefillNotificationsCold() noexcept;
    NUDDC_NOINLINE void FallbackEnrollMmcssCold() noexcept;
    NUDDC_NOINLINE bool RunLoop() noexcept;
    void CommitBufferBlock(int32_t doubleBufferIndex) noexcept;
    void ApplyRequestedAffinity(uint32_t requestedCpu,
                                uint32_t& lastRequestedCpu,
                                uint32_t& currentAppliedCpu) noexcept;

    // Pure non-atomic POD prefix encapsulated in a trivial standard-layout struct at offset 0:
    // zeroed in a single cold ZeroBytesNoSimd(&m_pod, sizeof(m_pod)) call in MmcssAudioThread().
    struct PodState {
        MmcssThreadConfig           cfg;
        HANDLE                      hThread;

        // Active bufferSwitch commit coordination (accessed exclusively on worker thread
        // after ReadCurrentThreadIdFast() == m_workerThreadId guard; plain bool avoids LOCK XCHG).
        // Isolated on its own 64B cache line so UI-polled m_running/m_workerThreadId never
        // false-share with audio worker writes on either x86 or x64.
        alignas(64) bool            inBufferSwitch;
        bool                        blockCommitted;
        int32_t                     pendingBufferIndex;

        // Producer-side state owned exclusively by the worker thread while running
        StereoInterleaveFn          activeInterleaveFn;
        uint64_t                    writeFrameIndex;
        uint64_t                    blocksDone;
        uint32_t                    activeSimdMode;

        // Off-stack cold live-tuning state & reusable ASIOTime buffer (worker-thread-only;
        // isolated from both the hot commit line and UI-shared m_lastReportedSamplePos line).
        alignas(64) RunLoopLiveState liveTuning;
        ASIOTime                     asioTime;
        HANDLE                       hAvrt;
        uint32_t                     prePinnedCpu;
    };
    static_assert(std::is_trivial_v<PodState> && std::is_standard_layout_v<PodState>,
                  "MmcssAudioThread::PodState must remain trivial standard-layout POD");

    PodState                       m_pod;

    // Read-mostly lifecycle atomics placed strictly AFTER m_pod (NEVER touched
    // by ZeroBytesNoSimd) and isolated on their own 64B cache line.
    alignas(64) std::atomic<bool>  m_running;
    std::atomic<DWORD>             m_workerThreadId;
    std::atomic<bool>              m_usingNoMmcss;

    // Monotonic sample position tracking (shared with getSamplePosition; isolated on its
    // own 64B cache line so host UI queries never false-share with audio worker state).
    alignas(64) mutable std::atomic<uint64_t> m_lastReportedSamplePos;
    std::atomic<uint64_t>                     m_cachedQpcFreqHz;
};
#pragma warning(pop)

inline constexpr MmcssAudioThread::CacheLineOffsets
MmcssAudioThread::GetCacheLineOffsets() noexcept
{
    return CacheLineOffsets{
        offsetof(MmcssAudioThread, m_pod) + offsetof(PodState, cfg),
        offsetof(MmcssAudioThread, m_running),
        offsetof(MmcssAudioThread, m_workerThreadId),
        offsetof(MmcssAudioThread, m_pod) + offsetof(PodState, inBufferSwitch),
        offsetof(MmcssAudioThread, m_pod) + offsetof(PodState, blocksDone),
        offsetof(MmcssAudioThread, m_pod) + offsetof(PodState, liveTuning),
        offsetof(MmcssAudioThread, m_pod) + offsetof(PodState, asioTime),
        offsetof(MmcssAudioThread, m_lastReportedSamplePos),
    };
}

static_assert(alignof(MmcssAudioThread) == 64U,
              "MmcssAudioThread must be 64B-aligned");
static_assert(MmcssAudioThread::GetCacheLineOffsets().cfg == 0U,
              "MmcssAudioThread::m_cfg must start at offset 0 (CL0)");
static_assert((MmcssAudioThread::GetCacheLineOffsets().inBufferSwitch % 64U) == 0U,
              "MmcssAudioThread::m_inBufferSwitch must be 64B cache-line aligned");
static_assert((MmcssAudioThread::GetCacheLineOffsets().liveTuning % 64U) == 0U,
              "MmcssAudioThread::m_liveTuning must be 64B cache-line aligned");
static_assert((MmcssAudioThread::GetCacheLineOffsets().running % 64U) == 0U,
              "MmcssAudioThread::m_running must be 64B cache-line aligned");
static_assert((MmcssAudioThread::GetCacheLineOffsets().running / 64U) !=
              (MmcssAudioThread::GetCacheLineOffsets().inBufferSwitch / 64U),
              "MmcssAudioThread::m_running and m_inBufferSwitch must be on distinct 64B cache lines");
static_assert((MmcssAudioThread::GetCacheLineOffsets().running / 64U) !=
              (MmcssAudioThread::GetCacheLineOffsets().lastReportedSamplePos / 64U),
              "MmcssAudioThread::m_running and m_lastReportedSamplePos must be on distinct 64B cache lines");
static_assert((MmcssAudioThread::GetCacheLineOffsets().workerThreadId / 64U) !=
              (MmcssAudioThread::GetCacheLineOffsets().inBufferSwitch / 64U),
              "MmcssAudioThread::m_workerThreadId and m_inBufferSwitch must be on distinct 64B cache lines");
static_assert((MmcssAudioThread::GetCacheLineOffsets().inBufferSwitch / 64U) ==
              (MmcssAudioThread::GetCacheLineOffsets().blocksDone / 64U),
              "MmcssAudioThread worker-owned state must share one 64B cache line");
static_assert((MmcssAudioThread::GetCacheLineOffsets().blocksDone / 64U) !=
              (MmcssAudioThread::GetCacheLineOffsets().liveTuning / 64U),
              "MmcssAudioThread hot commit state and m_liveTuning must be on distinct 64B cache lines");
static_assert((MmcssAudioThread::GetCacheLineOffsets().liveTuning / 64U) !=
              (MmcssAudioThread::GetCacheLineOffsets().lastReportedSamplePos / 64U),
              "MmcssAudioThread::m_liveTuning and m_lastReportedSamplePos must be on distinct 64B cache lines");
static_assert((MmcssAudioThread::GetCacheLineOffsets().asioTime / 64U) !=
              (MmcssAudioThread::GetCacheLineOffsets().lastReportedSamplePos / 64U),
              "MmcssAudioThread::m_asioTime and m_lastReportedSamplePos must be on distinct 64B cache lines");
static_assert((MmcssAudioThread::GetCacheLineOffsets().blocksDone / 64U) !=
              (MmcssAudioThread::GetCacheLineOffsets().lastReportedSamplePos / 64U),
              "MmcssAudioThread worker state and m_lastReportedSamplePos must be on distinct 64B cache lines");

} // namespace nuddc::asio
