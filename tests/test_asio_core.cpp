/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * test_asio_core.cpp - Directly exercises production ASIO user-space modules:
 *   - asio/interleave_simd.cpp + asio/interleave_avx2.cpp
 *   - asio/mmcss_thread.cpp + asio/mmcss_thread.h
 *
 * Regression coverage:
 *   1. Scalar == SSE2 == AVX2 bit-exactness across unaligned pointers & all tail lengths
 *   2. Mono / null-channel interleaving & canary out-of-bounds protection
 *   3. Ring wraparound writer & bounds/non-power-of-two guards (PCM & DSD silence)
 *   4. v2 DSD U32 BE/LE byte-order & 0x69696969 null-channel silence
 *   5. QpcTicksToNanoseconds exactness & >18.4 GHz overflow-proof math
 *   6. ComputeTargetRingFill / ComputeNotifyLowWaterMark invariants across all rates/buffers
 *   7. ReadInterpolatedPosition monotonicity, max(2*activeUrbMs, 32ms) cap, reset, and torn-pair resilience
 *   8. Live MmcssAudioThread Start -> Stop -> Start (single-event WaitForSingleObject),
 *      outputReady() double-commit guard, TimeInfo-only host fallback + kSpeedValid flag,
 *      live SSE2<->AVX2 switch, hard CPU affinity, compact-ring (16k) wrap-around & zero stalls,
 *      MmcssAudioThread cache-line isolation, and NUDDC_STATE_ERROR exit
 */

#include "interleave_simd.h"
#include "mmcss_thread.h"
#include "nuddc_asio.h"
#include "nuddc_abi.h"
#include "test_framework.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <malloc.h>
#include <new>
#include <thread>
#include <vector>

namespace {

using namespace nuddc::asio;

constexpr int32_t kCanary = static_cast<int32_t>(0xDEADBEEFU);

inline int32_t SampleL(uint32_t idx) {
    return static_cast<int32_t>((idx * 2654435761U) ^ 0x13579BDFU);
}

inline int32_t SampleR(uint32_t idx) {
    return static_cast<int32_t>((idx * 2246822519U) ^ 0x2468ACE0U);
}

struct TestShm {
    uint8_t* raw = nullptr;
    NUDDC_SHM_HEADER* hdr = nullptr;
    int32_t* ring = nullptr;

    TestShm() {
        raw = static_cast<uint8_t*>(_aligned_malloc(NUDDC_SHM_TOTAL_BYTES, 4096));
        if (raw != nullptr) {
            std::memset(raw, 0, NUDDC_SHM_TOTAL_BYTES);
            hdr = reinterpret_cast<NUDDC_SHM_HEADER*>(raw);
            ring = NUDDC_SHM_RING_FRAMES_S32(hdr);
            hdr->Meta.Magic = NUDDC_ABI_MAGIC;
            hdr->Meta.AbiVersion = NUDDC_ABI_VERSION;
            hdr->Meta.RingCapacityFrames = NUDDC_RING_CAPACITY_FRAMES;
            hdr->Meta.RingMask = NUDDC_RING_MASK;
            hdr->Meta.FrameStrideBytes = NUDDC_FRAME_STRIDE_BYTES;
            hdr->Meta.SampleRateHz = 48000U;
            hdr->Meta.FormatTag = NUDDC_FMT_PCM_S32LE;
            hdr->Meta.AsioBufferFrames = 256U;
            hdr->Meta.SilenceWord = NUDDC_SILENCE_WORD_PCM;
            hdr->Meta.Channels = NUDDC_CHANNELS;
            hdr->Meta.QpcFrequencyHz = GetCachedQpcFrequencyHz();
            hdr->Consumer.RequestedAsioCpu = NUDDC_CPU_UNCHANGED;
            hdr->Consumer.RequestedSimdMode = NUDDC_SIMD_SSE2;
            hdr->Consumer.ActiveUrbMs = 4U;
            hdr->Consumer.StreamState = NUDDC_STATE_RUNNING;
        }
    }

    ~TestShm() {
        if (raw != nullptr) {
            _aligned_free(raw);
            raw = nullptr;
        }
    }

    TestShm(const TestShm&) = delete;
    TestShm& operator=(const TestShm&) = delete;
};

struct LiveHostFixture {
    MmcssAudioThread* thread = nullptr;
    int32_t* ch0[2] = { nullptr, nullptr };
    int32_t* ch1[2] = { nullptr, nullptr };
    uint32_t blockFrames = 256U;
    bool callDoubleOutputReady = false;
    bool callReentrantStop = false;
    std::atomic<uint32_t> callbacksFired{0};
    std::atomic<uint32_t> timeInfoCallbacksFired{0};
    std::atomic<uint32_t> resetRequestsReceived{0};
    std::atomic<bool> sawOnWorkerThread{false};
    std::atomic<uint64_t> lastTimeInfoPos{0};
    std::atomic<bool> timeInfoMonotonicViolated{false};
    std::atomic<uint32_t> lastTimeInfoFlags{0};
    std::atomic<bool> timeInfoSpeedOrFlagsInvalid{false};
    std::atomic<uint32_t> producedSeq{0};
    DWORD_PTR processAffinityMask = 0;
    std::atomic<bool> probeThreadAffinity{false};
    std::atomic<uint64_t> observedThreadAffinityMask{0ULL};
    std::atomic<uint32_t> latenciesChangedReceived{0};
    std::atomic<bool> sawOnWorkerThreadInLatenciesChanged{false};
};

LiveHostFixture* g_liveFixture = nullptr;

enum class ResetTestMode {
    CountOnly = 0,
    SyncStopAndDelete = 1,
    CrossThreadBlockUntilStop = 2
};

struct ResetStressFixture {
    MmcssAudioThread*      worker = nullptr;
    ResetTestMode          mode = ResetTestMode::CountOnly;
    HANDLE                 hResetEntered = nullptr;
    HANDLE                 hUiStopDone = nullptr;
    HANDLE                 hResetDone = nullptr;
    HANDLE                 hExitTrampolineDone = nullptr;
    std::atomic<uint32_t>  resetCount{0};
    std::atomic<bool>      sawOnWorkerThreadInReset{false};
    std::atomic<bool>      sawHandleAfterStop{false};
    std::atomic<bool>      crossThreadUnblocked{false};
    std::atomic<bool>      trampolineSawClearedTid{false};
    std::atomic<bool>      triggerRequestAsyncStopInSwitch{false};
    std::atomic<uint32_t>  switchCount{0};
};

ResetStressFixture* g_resetStressFixture = nullptr;

ASIOInt32 MockResetStressAsioMessage(ASIOInt32 selector,
                                     ASIOInt32 /*value*/,
                                     void* /*message*/,
                                     double* /*opt*/) {
    ResetStressFixture* fx = g_resetStressFixture;
    if (fx == nullptr || selector != kAsioResetRequest) {
        return 0;
    }

    if (fx->worker != nullptr && fx->worker->IsOnWorkerThread()) {
        fx->sawOnWorkerThreadInReset.store(true, std::memory_order_release);
    }

    if (fx->mode == ResetTestMode::SyncStopAndDelete) {
        MmcssAudioThread* w = fx->worker;
        if (w != nullptr) {
            w->Stop();
            if (w->HasThreadHandle()) {
                fx->sawHandleAfterStop.store(true, std::memory_order_release);
            }
            fx->worker = nullptr;
            delete w;
        }
    } else if (fx->mode == ResetTestMode::CrossThreadBlockUntilStop) {
        if (fx->hResetEntered != nullptr) {
            SetEvent(fx->hResetEntered);
        }
        if (fx->hUiStopDone != nullptr) {
            const DWORD wRes = WaitForSingleObject(fx->hUiStopDone, 3000U);
            if (wRes == WAIT_OBJECT_0) {
                fx->crossThreadUnblocked.store(true, std::memory_order_release);
            }
        }
    }

    fx->resetCount.fetch_add(1U, std::memory_order_release);
    if (fx->hResetDone != nullptr) {
        SetEvent(fx->hResetDone);
    }
    return 1;
}

void MockResetStressBufferSwitch(ASIOInt32 /*doubleBufferIndex*/, ASIOBool /*directProcess*/) {
    ResetStressFixture* fx = g_resetStressFixture;
    if (fx == nullptr) {
        return;
    }
    fx->switchCount.fetch_add(1U, std::memory_order_release);
    if (fx->triggerRequestAsyncStopInSwitch.exchange(false, std::memory_order_acq_rel) &&
        fx->worker != nullptr) {
        fx->worker->RequestAsyncStop();
    }
}

void MockDeferredExitTrampoline(void* ctx) noexcept {
    auto* fx = static_cast<ResetStressFixture*>(ctx);
    if (fx == nullptr) {
        return;
    }
    MmcssAudioThread* w = fx->worker;
    if (w != nullptr) {
        const bool tidCleared = (!w->IsOnWorkerThread() && !w->HasActiveWorkerId());
        fx->trampolineSawClearedTid.store(tidCleared, std::memory_order_release);
        w->DetachCurrentThreadHandle();
        fx->worker = nullptr;
        delete w;
    }
    if (fx->hExitTrampolineDone != nullptr) {
        SetEvent(fx->hExitTrampolineDone);
    }
}

ASIOInt32 MockAsioMessage(ASIOInt32 selector, ASIOInt32 value, void* /*message*/, double* /*opt*/) {
    LiveHostFixture* fx = g_liveFixture;
    if (fx == nullptr) {
        return 0;
    }
    if (selector == kAsioSelectorSupported) {
        return (value == kAsioResetRequest || value == kAsioLatenciesChanged) ? 1 : 0;
    }
    if (selector == kAsioResetRequest) {
        fx->resetRequestsReceived.fetch_add(1U, std::memory_order_release);
        return 1;
    }
    if (selector == kAsioLatenciesChanged) {
        if (fx->thread != nullptr && fx->thread->IsOnWorkerThread()) {
            fx->sawOnWorkerThreadInLatenciesChanged.store(true, std::memory_order_release);
        }
        fx->latenciesChangedReceived.fetch_add(1U, std::memory_order_release);
        return 1;
    }
    return 0;
}

void FillHostBlock(LiveHostFixture* fx, int32_t bufIdx) {
    const uint32_t seq = fx->producedSeq.fetch_add(1U, std::memory_order_relaxed);
    const uint32_t base = seq * fx->blockFrames;
    for (uint32_t i = 0; i < fx->blockFrames; ++i) {
        fx->ch0[bufIdx][i] = SampleL(base + i);
        fx->ch1[bufIdx][i] = SampleR(base + i);
    }
}

void MockBufferSwitch(ASIOInt32 doubleBufferIndex, ASIOBool /*directProcess*/) {
    LiveHostFixture* fx = g_liveFixture;
    if (fx == nullptr) {
        return;
    }
    if (fx->thread != nullptr && fx->thread->IsOnWorkerThread()) {
        fx->sawOnWorkerThread.store(true, std::memory_order_release);
    }
    if (fx->probeThreadAffinity.load(std::memory_order_acquire) && fx->processAffinityMask != 0) {
        HANDLE hSelf = GetCurrentThread();
        const DWORD_PTR prevMask = SetThreadAffinityMask(hSelf, fx->processAffinityMask);
        if (prevMask != 0) {
            if (prevMask != fx->processAffinityMask) {
                (void)SetThreadAffinityMask(hSelf, prevMask);
            }
            fx->observedThreadAffinityMask.store(static_cast<uint64_t>(prevMask), std::memory_order_release);
        }
    }
    const int32_t idx = (doubleBufferIndex != 0) ? 1 : 0;
    FillHostBlock(fx, idx);
    fx->callbacksFired.fetch_add(1U, std::memory_order_release);
    if (fx->callReentrantStop && fx->thread != nullptr) {
        fx->thread->Stop();
        return;
    }
    if (fx->callDoubleOutputReady && fx->thread != nullptr) {
        /* Call outputReady() twice in one callback to verify double-commit prevention. */
        fx->thread->OnHostOutputReady();
        fx->thread->OnHostOutputReady();
    }
}

ASIOTime* MockBufferSwitchTimeInfo(ASIOTime* params, ASIOInt32 doubleBufferIndex, ASIOBool /*directProcess*/) {
    LiveHostFixture* fx = g_liveFixture;
    if (fx == nullptr) {
        return params;
    }
    if (params != nullptr) {
#if NATIVE_INT64
        const uint64_t pos = static_cast<uint64_t>(params->timeInfo.samplePosition);
#else
        const uint64_t pos = (static_cast<uint64_t>(params->timeInfo.samplePosition.hi) << 32) |
                             static_cast<uint64_t>(params->timeInfo.samplePosition.lo);
#endif
        const uint64_t prev = fx->lastTimeInfoPos.exchange(pos, std::memory_order_relaxed);
        if (pos < prev) {
            fx->timeInfoMonotonicViolated.store(true, std::memory_order_release);
        }
        const uint32_t flags = static_cast<uint32_t>(params->timeInfo.flags);
        fx->lastTimeInfoFlags.store(flags, std::memory_order_release);
        constexpr uint32_t kReqFlags =
            static_cast<uint32_t>(kSystemTimeValid | kSamplePositionValid | kSampleRateValid | kSpeedValid);
        if ((flags & kReqFlags) != kReqFlags || params->timeInfo.speed != 1.0) {
            fx->timeInfoSpeedOrFlagsInvalid.store(true, std::memory_order_release);
        }
    }
    const int32_t idx = (doubleBufferIndex != 0) ? 1 : 0;
    FillHostBlock(fx, idx);
    fx->timeInfoCallbacksFired.fetch_add(1U, std::memory_order_release);
    return params;
}

}  // namespace

NUDDC_TEST(SimdInterleaveBitExactAllTailsAndUnaligned) {
    const uint32_t testCounts[] = {
        0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 9U, 11U, 15U, 16U, 17U,
        31U, 32U, 33U, 63U, 64U, 65U, 255U, 256U, 257U, 1023U, 1024U, 1025U
    };
    const bool hasAvx2 = (GetMaxSupportedSimdLevel() == SimdLevel::Avx2);

    std::vector<int32_t> srcL(1040U, 0);
    std::vector<int32_t> srcR(1040U, 0);
    for (uint32_t i = 0; i < 1040U; ++i) {
        srcL[i] = SampleL(i);
        srcR[i] = SampleR(i);
    }

    for (uint32_t count : testCounts) {
        for (uint32_t off = 0U; off < 4U; ++off) {
            const size_t totalDst = static_cast<size_t>(count) * 2U + 16U;
            std::vector<int32_t> ref(totalDst, kCanary);
            std::vector<int32_t> sse(totalDst, kCanary);
            std::vector<int32_t> sseNt(totalDst, kCanary);
            std::vector<int32_t> noSimd(totalDst, kCanary);
            std::vector<int32_t> avx(totalDst, kCanary);

            const size_t dstOff = 4U + off;
            InterleavePcmS32_Scalar(ref.data() + dstOff, srcL.data() + off, srcR.data() + off, count);
            InterleavePcmS32_Sse2(sse.data() + dstOff, srcL.data() + off, srcR.data() + off, count);
            NuddcInterleavePcmS32Sse2Nt(sseNt.data() + dstOff, srcL.data() + off, srcR.data() + off, count);
            NuddcInterleavePcmS32NoSimd(noSimd.data() + dstOff, srcL.data() + off, srcR.data() + off, count);

            NUDDC_EXPECT_EQ(std::memcmp(ref.data(), sse.data(), totalDst * sizeof(int32_t)), 0);
            NUDDC_EXPECT_EQ(std::memcmp(ref.data(), sseNt.data(), totalDst * sizeof(int32_t)), 0);
            NUDDC_EXPECT_EQ(std::memcmp(ref.data(), noSimd.data(), totalDst * sizeof(int32_t)), 0);
            for (size_t g = 0; g < dstOff; ++g) {
                NUDDC_EXPECT_EQ(sse[g], kCanary);
                NUDDC_EXPECT_EQ(sseNt[g], kCanary);
                NUDDC_EXPECT_EQ(noSimd[g], kCanary);
            }
            for (size_t g = dstOff + static_cast<size_t>(count) * 2U; g < totalDst; ++g) {
                NUDDC_EXPECT_EQ(sse[g], kCanary);
                NUDDC_EXPECT_EQ(sseNt[g], kCanary);
                NUDDC_EXPECT_EQ(noSimd[g], kCanary);
            }

            if (hasAvx2) {
                InterleavePcmS32_Avx2(avx.data() + dstOff, srcL.data() + off, srcR.data() + off, count);
                NUDDC_EXPECT_EQ(std::memcmp(ref.data(), avx.data(), totalDst * sizeof(int32_t)), 0);
            }
        }
    }

    /* Explicit 16-byte aligned destination test for MOVNTDQ streaming path + mod 16 = 0/4/8/12 */
    {
        auto* alignedDst = static_cast<int32_t*>(_aligned_malloc((1040U * 2U + 16U) * sizeof(int32_t), 64U));
        NUDDC_ASSERT_TRUE(alignedDst != nullptr);
        for (uint32_t count : testCounts) {
            for (uint32_t dstLead = 0U; dstLead < 4U; ++dstLead) {
                const size_t total = static_cast<size_t>(count) * 2U + 16U;
                std::vector<int32_t> ref(total, kCanary);
                for (size_t k = 0; k < total; ++k) {
                    alignedDst[k] = kCanary;
                }
                const size_t off = 4U + dstLead; /* covers mod 16 = 0, 4, 8, 12 bytes */
                InterleavePcmS32_Scalar(ref.data() + off, srcL.data() + dstLead, srcR.data() + dstLead, count);
                NuddcInterleavePcmS32Sse2Nt(alignedDst + off, srcL.data() + dstLead, srcR.data() + dstLead, count);
                NUDDC_EXPECT_EQ(std::memcmp(ref.data(), alignedDst, total * sizeof(int32_t)), 0);
            }
        }
        _aligned_free(alignedDst);
    }

    /* Dispatcher mode resolution (SSE2, AVX2, SSE2_NT, NOSIMD) */
    NUDDC_EXPECT_TRUE(ResolvePcmS32InterleaverForMode(NUDDC_SIMD_SSE2) != nullptr);
    NUDDC_EXPECT_TRUE(ResolvePcmS32InterleaverForMode(NUDDC_SIMD_AVX2) != nullptr);
    NUDDC_EXPECT_TRUE(ResolvePcmS32InterleaverForMode(NUDDC_SIMD_SSE2_NT) != nullptr);
    NUDDC_EXPECT_EQ(ResolvePcmS32InterleaverForMode(NUDDC_SIMD_NOSIMD), &NuddcInterleavePcmS32NoSimd);
    if (GetMaxSupportedSimdLevel() >= SimdLevel::Sse2) {
        NUDDC_EXPECT_EQ(ResolvePcmS32InterleaverForMode(NUDDC_SIMD_SSE2), &InterleavePcmS32_Sse2);
        NUDDC_EXPECT_EQ(ResolvePcmS32InterleaverForMode(NUDDC_SIMD_SSE2_NT), &NuddcInterleavePcmS32Sse2Nt);
    }
    if (hasAvx2) {
        NUDDC_EXPECT_EQ(ResolvePcmS32InterleaverForMode(NUDDC_SIMD_AVX2), &InterleavePcmS32_Avx2);
    }
}

NUDDC_TEST(SimdInterleaveNullAndMonoChannels) {
    const uint32_t counts[] = { 1U, 3U, 4U, 5U, 7U, 8U, 9U, 17U, 65U };
    const bool hasAvx2 = (GetMaxSupportedSimdLevel() == SimdLevel::Avx2);

    std::vector<int32_t> src(70U, 0);
    for (uint32_t i = 0; i < 70U; ++i) {
        src[i] = SampleL(i + 100U);
    }

    for (uint32_t count : counts) {
        const size_t total = static_cast<size_t>(count) * 2U + 16U;
        for (uint32_t lead = 0U; lead < 4U; ++lead) {
            /* lead=0,1,2,3 covers 16B-aligned, +4B, +8B (1-frame odd), +12B destinations */
            const size_t dstOff = 4U + lead;
            for (int mode = 0; mode < 3; ++mode) {
                const int32_t* ch0 = (mode == 0) ? src.data() + 1 : nullptr;
                const int32_t* ch1 = (mode == 1) ? src.data() + 2 : nullptr;

                std::vector<int32_t> ref(total, kCanary);
                std::vector<int32_t> sse(total, kCanary);
                std::vector<int32_t> sseNt(total, kCanary);
                std::vector<int32_t> noSimd(total, kCanary);
                std::vector<int32_t> avx(total, kCanary);

                InterleavePcmS32_Scalar(ref.data() + dstOff, ch0, ch1, count);
                InterleavePcmS32_Sse2(sse.data() + dstOff, ch0, ch1, count);
                NuddcInterleavePcmS32Sse2Nt(sseNt.data() + dstOff, ch0, ch1, count);
                NuddcInterleavePcmS32NoSimd(noSimd.data() + dstOff, ch0, ch1, count);
                NUDDC_EXPECT_EQ(std::memcmp(ref.data(), sse.data(), total * sizeof(int32_t)), 0);
                NUDDC_EXPECT_EQ(std::memcmp(ref.data(), sseNt.data(), total * sizeof(int32_t)), 0);
                NUDDC_EXPECT_EQ(std::memcmp(ref.data(), noSimd.data(), total * sizeof(int32_t)), 0);

                for (uint32_t i = 0; i < count; ++i) {
                    NUDDC_EXPECT_EQ(sse[dstOff + i * 2U], (ch0 != nullptr) ? ch0[i] : 0);
                    NUDDC_EXPECT_EQ(sse[dstOff + i * 2U + 1U], (ch1 != nullptr) ? ch1[i] : 0);
                }
                if (hasAvx2) {
                    InterleavePcmS32_Avx2(avx.data() + dstOff, ch0, ch1, count);
                    NUDDC_EXPECT_EQ(std::memcmp(ref.data(), avx.data(), total * sizeof(int32_t)), 0);
                }
            }
        }
    }

    /* Explicit 64B-aligned buffer verifying MOVNTDQ path for null/mono channels at +0B and +8B offsets */
    {
        auto* alignedDst = static_cast<int32_t*>(_aligned_malloc((70U * 2U + 16U) * sizeof(int32_t), 64U));
        NUDDC_ASSERT_TRUE(alignedDst != nullptr);
        for (uint32_t count : counts) {
            for (uint32_t offWords : { 4U, 6U }) { /* 16B aligned & 16B+8B odd-frame aligned */
                const size_t total = static_cast<size_t>(count) * 2U + 16U;
                for (int mode = 0; mode < 3; ++mode) {
                    const int32_t* ch0 = (mode == 0) ? src.data() + 1 : nullptr;
                    const int32_t* ch1 = (mode == 1) ? src.data() + 2 : nullptr;
                    std::vector<int32_t> ref(total, kCanary);
                    for (size_t k = 0; k < total; ++k) {
                        alignedDst[k] = kCanary;
                    }
                    InterleavePcmS32_Scalar(ref.data() + offWords, ch0, ch1, count);
                    NuddcInterleavePcmS32Sse2Nt(alignedDst + offWords, ch0, ch1, count);
                    NUDDC_EXPECT_EQ(std::memcmp(ref.data(), alignedDst, total * sizeof(int32_t)), 0);
                }
            }
        }
        _aligned_free(alignedDst);
    }
}

NUDDC_TEST(RingWriterWraparoundAndBoundsSafety) {
    constexpr uint32_t kCap = 128U;
    std::vector<int32_t> ringMem(kCap * 2U + 16U, kCanary);
    int32_t* ring = ringMem.data() + 8;

    std::vector<int32_t> ch0(kCap, 0);
    std::vector<int32_t> ch1(kCap, 0);
    for (uint32_t i = 0; i < kCap; ++i) {
        ch0[i] = SampleL(i);
        ch1[i] = SampleR(i);
    }

    /* Wraparound across boundary with odd start and odd length */
    WriteInterleavedToRing(&InterleavePcmS32_Sse2, ring, kCap, 123ULL, ch0.data(), ch1.data(), 19U);
    for (uint32_t i = 0; i < 19U; ++i) {
        const uint32_t pos = (123U + i) & (kCap - 1U);
        NUDDC_EXPECT_EQ(ring[pos * 2U], ch0[i]);
        NUDDC_EXPECT_EQ(ring[pos * 2U + 1U], ch1[i]);
    }
    /* Canaries untouched */
    for (size_t g = 0; g < 8U; ++g) {
        NUDDC_EXPECT_EQ(ringMem[g], kCanary);
        NUDDC_EXPECT_EQ(ringMem[8U + kCap * 2U + g], kCanary);
    }

    /* Out-of-bounds frameCount > capacity and non-power-of-two capacity must safely no-op */
    std::fill(ringMem.begin(), ringMem.end(), kCanary);
    WriteInterleavedToRing(&InterleavePcmS32_Sse2, ring, kCap, 10ULL, ch0.data(), ch1.data(), kCap + 1U);
    WriteInterleavedToRing(&InterleavePcmS32_Sse2, ring, 100U, 10ULL, ch0.data(), ch1.data(), 16U);
    for (int32_t v : ringMem) {
        NUDDC_EXPECT_EQ(v, kCanary);
    }

    /* WriteSilenceToRingForMode (SSE2, SSE2-NT, 0-SIMD, 0-SIMD-NT) wraparound + >= capacity clamp */
    for (uint32_t sm : { static_cast<uint32_t>(NUDDC_SIMD_SSE2),
                         static_cast<uint32_t>(NUDDC_SIMD_SSE2_NT),
                         static_cast<uint32_t>(NUDDC_SIMD_NOSIMD),
                         static_cast<uint32_t>(NUDDC_SIMD_NOSIMD_NT) }) {
        std::fill(ringMem.begin(), ringMem.end(), kCanary);
        WriteSilenceToRingForMode(ring, kCap, 125ULL, 11U, NUDDC_SILENCE_WORD_DSD, sm);
        for (uint32_t i = 0; i < 11U; ++i) {
            const uint32_t pos = (125U + i) & (kCap - 1U);
            NUDDC_EXPECT_EQ(ring[pos * 2U], static_cast<int32_t>(NUDDC_SILENCE_WORD_DSD));
            NUDDC_EXPECT_EQ(ring[pos * 2U + 1U], static_cast<int32_t>(NUDDC_SILENCE_WORD_DSD));
        }
        /* Untouched interior frames remain canary */
        NUDDC_EXPECT_EQ(ring[124U * 2U], kCanary);
        NUDDC_EXPECT_EQ(ring[8U * 2U], kCanary);

        WriteSilenceToRingForMode(ring, kCap, 37ULL, kCap * 4U, NUDDC_SILENCE_WORD_PCM, sm);
        for (uint32_t i = 0; i < kCap * 2U; ++i) {
            NUDDC_EXPECT_EQ(ring[i], 0);
        }
        for (size_t g = 0; g < 8U; ++g) {
            NUDDC_EXPECT_EQ(ringMem[g], kCanary);
            NUDDC_EXPECT_EQ(ringMem[8U + kCap * 2U + g], kCanary);
        }
    }
}

NUDDC_TEST(DsdPackerBeLeAndSilenceWords) {
    const uint8_t lBytes[8] = { 0x11, 0x22, 0x33, 0x44, 0xAA, 0xBB, 0xCC, 0xDD };
    const uint8_t rBytes[8] = { 0x55, 0x66, 0x77, 0x88, 0x01, 0x02, 0x03, 0x04 };
    uint32_t out[4] = {};

    PackDsdU32Be_Scalar(out, lBytes, rBytes, 2U);
    NUDDC_EXPECT_EQ(out[0], 0x11223344U);
    NUDDC_EXPECT_EQ(out[1], 0x55667788U);
    NUDDC_EXPECT_EQ(out[2], 0xAABBCCDDU);
    NUDDC_EXPECT_EQ(out[3], 0x01020304U);

    PackDsdU32Le_Scalar(out, lBytes, nullptr, 2U);
    NUDDC_EXPECT_EQ(out[0], 0x44332211U);
    NUDDC_EXPECT_EQ(out[1], NUDDC_SILENCE_WORD_DSD);
    NUDDC_EXPECT_EQ(out[2], 0xDDCCBBAAU);
    NUDDC_EXPECT_EQ(out[3], NUDDC_SILENCE_WORD_DSD);
}

NUDDC_TEST(QpcTicksToNanosecondsPrecisionAndOverflowSafety) {
    /* 10 MHz fast path */
    NUDDC_EXPECT_EQ(QpcTicksToNanoseconds(0ULL, 10000000ULL), 0ULL);
    NUDDC_EXPECT_EQ(QpcTicksToNanoseconds(12345678ULL, 10000000ULL), 1234567800ULL);
    NUDDC_EXPECT_EQ(QpcTicksToNanoseconds(UINT64_MAX, 10000000ULL), UINT64_MAX);

    /* Zero frequency guard */
    NUDDC_EXPECT_EQ(QpcTicksToNanoseconds(999ULL, 0ULL), 0ULL);

    /* Standard non-10MHz frequency */
    NUDDC_EXPECT_EQ(QpcTicksToNanoseconds(24000000ULL, 24000000ULL), 1000000000ULL);
    NUDDC_EXPECT_EQ(QpcTicksToNanoseconds(12000000ULL, 24000000ULL), 500000000ULL);

    /* Extreme > 18.4 GHz frequency where (rem * 1e9) would overflow uint64_t without 128-bit math */
    constexpr uint64_t kHugeFreq = 25000000000ULL; /* 25 GHz */
    constexpr uint64_t kHalfSec  = kHugeFreq / 2ULL;
    NUDDC_EXPECT_EQ(QpcTicksToNanoseconds(kHalfSec, kHugeFreq), 500000000ULL);
    NUDDC_EXPECT_EQ(QpcTicksToNanoseconds(kHugeFreq - 1ULL, kHugeFreq), 999999999ULL);
    NUDDC_EXPECT_EQ(QpcTicksToNanoseconds(kHugeFreq * 3ULL + kHalfSec, kHugeFreq), 3500000000ULL);
}

NUDDC_TEST(TargetRingFillAndLowWaterMarkInvariants) {
    const uint32_t rates[]  = { 44100U, 48000U, 88200U, 96000U, 176400U, 192000U, 352800U, 384000U };
    const uint32_t urbs[]   = { 1U, 2U, 4U, 8U, 16U };
    const uint32_t blocks[] = { 64U, 100U, 256U, 441U, 512U, 1024U, 2048U, 4096U };

    for (uint32_t r : rates) {
        for (uint32_t u : urbs) {
            if (u == 16U && r > 192000U) {
                continue; /* 16 ms OUT URB is <= 192 kHz */
            }
            for (uint32_t b : blocks) {
                const uint32_t target = ComputeTargetRingFill(b, u, r, NUDDC_RING_CAPACITY_FRAMES);
                const uint32_t low    = ComputeNotifyLowWaterMark(target, b);
                NUDDC_EXPECT_EQ(target % 8U, 0U);
                NUDDC_EXPECT_GE(target, b * 2U);
                NUDDC_EXPECT_LE(target, NUDDC_RING_CAPACITY_FRAMES - b);
                NUDDC_EXPECT_EQ(low, target - b);
            }
        }
    }

    /* Live 8 ms -> 16 ms transition headroom: low-water mark at 8 ms covers a full 16 ms URB */
    for (uint32_t r : { 44100U, 48000U, 96000U, 192000U }) {
        const uint32_t urb16Frames = (r * 16U + 999U) / 1000U;
        for (uint32_t b : blocks) {
            const uint32_t target8 = ComputeTargetRingFill(b, 8U, r, NUDDC_RING_CAPACITY_FRAMES);
            const uint32_t low8    = ComputeNotifyLowWaterMark(target8, b);
            NUDDC_EXPECT_GE(low8, urb16Frames);
        }
    }

    /* Queue-aware ComputeTargetRingFill regression (A1): 48k/1024/16ms/Q6 & 48k/256/16ms/Q3 */
    {
        const uint32_t t48kQ6 = ComputeTargetRingFill(1024U, 16U, 48000U, NUDDC_RING_CAPACITY_FRAMES, 6U);
        const uint32_t l48kQ6 = ComputeNotifyLowWaterMark(t48kQ6, 1024U);
        /* 6 x 16ms @ 48kHz = 4608 in-flight frames; lowWaterMark must cover full queue depth */
        NUDDC_EXPECT_GE(l48kQ6, 4608U + 16U);
        NUDDC_EXPECT_GE(t48kQ6, 4608U + 16U + 1024U);
        NUDDC_EXPECT_LE(t48kQ6, NUDDC_RING_CAPACITY_FRAMES / 2U);
        NUDDC_EXPECT_LT(l48kQ6, t48kQ6);
        NUDDC_EXPECT_EQ(t48kQ6 % 8U, 0U);

        const uint32_t t48kQ3 = ComputeTargetRingFill(256U, 16U, 48000U, NUDDC_RING_CAPACITY_FRAMES, 3U);
        const uint32_t l48kQ3 = ComputeNotifyLowWaterMark(t48kQ3, 256U);
        /* 3 x 16ms @ 48kHz = 2304 in-flight frames; lowWaterMark must cover full queue depth */
        NUDDC_EXPECT_GE(l48kQ3, 2304U + 16U);
        NUDDC_EXPECT_GE(t48kQ3, 2304U + 16U + 256U);
        NUDDC_EXPECT_LE(t48kQ3, NUDDC_RING_CAPACITY_FRAMES / 2U);
        NUDDC_EXPECT_LT(l48kQ3, t48kQ3);
        NUDDC_EXPECT_EQ(t48kQ3 % 8U, 0U);

        /* Increasing queue 3 -> 6 at 16 ms must strictly increase targetFill and lowWaterMark */
        const uint32_t t48k1024Q3 = ComputeTargetRingFill(1024U, 16U, 48000U, NUDDC_RING_CAPACITY_FRAMES, 3U);
        NUDDC_EXPECT_LT(t48k1024Q3, t48kQ6);

        /* 192k/4096/16ms/Q6: covers 18432 frames and remains capped safely <= ringCapacity / 2 */
        const uint32_t t192kQ6 = ComputeTargetRingFill(4096U, 16U, 192000U, NUDDC_RING_CAPACITY_FRAMES, 6U);
        const uint32_t l192kQ6 = ComputeNotifyLowWaterMark(t192kQ6, 4096U);
        NUDDC_EXPECT_GE(l192kQ6, 18432U + 16U);
        NUDDC_EXPECT_LE(t192kQ6, NUDDC_RING_CAPACITY_FRAMES / 2U);
        NUDDC_EXPECT_LT(l192kQ6, t192kQ6);

        /* Legacy activeQueueCount == 0 falls back cleanly to default Q=3 */
        NUDDC_EXPECT_EQ(ComputeTargetRingFill(1024U, 16U, 48000U, NUDDC_RING_CAPACITY_FRAMES, 0U), t48k1024Q3);
    }

    /* Edge cases: zero/tiny capacity must not underflow */
    NUDDC_EXPECT_EQ(ComputeTargetRingFill(0U, 8U, 44100U, 65536U), 0U);
    NUDDC_EXPECT_EQ(ComputeTargetRingFill(256U, 8U, 44100U, 0U), 0U);
    NUDDC_EXPECT_LE(ComputeTargetRingFill(256U, 8U, 44100U, 128U), 128U);
}

NUDDC_TEST(ReadInterpolatedPositionMonotonicityCapAndReset) {
    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);

    MmcssAudioThread tracker;
    const uint64_t qpcFreq = shm.hdr->Meta.QpcFrequencyHz;
    LARGE_INTEGER nowLi{};
    QueryPerformanceCounter(&nowLi);
    const uint64_t now = static_cast<uint64_t>(nowLi.QuadPart);

    /* Stale timestamp (2 seconds old) must cap extrapolation to max(2*activeUrbMs, 32ms)
       (= 1536 frames @ 48 kHz for activeUrbMs in {1, 2, 4, 8, 16}, strictly tighter than old 100ms). */
    const uint64_t staleQpc = (now > qpcFreq * 2ULL) ? (now - qpcFreq * 2ULL) : 1ULL;
    const uint32_t testUrbs[] = { 1U, 4U, 8U, 16U, 0U, 99U };
    for (uint32_t urbMs : testUrbs) {
        tracker.ResetPositionTracking();
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, urbMs);
        ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 10000ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, staleQpc);

        const uint32_t effUrb = (urbMs >= NUDDC_MIN_URB_MS && urbMs <= NUDDC_MAX_URB_MS) ? urbMs : 8U;
        const uint32_t capMs  = (2U * effUrb > 32U) ? (2U * effUrb) : 32U;
        const uint64_t maxExtraFrames = (48000ULL * static_cast<uint64_t>(capMs)) / 1000ULL;

        const TimingSnapshot snapCap = tracker.ReadInterpolatedPosition(shm.hdr, 48000U);
        NUDDC_EXPECT_LE(snapCap.samplePosition, 10000ULL + maxExtraFrames);
        NUDDC_EXPECT_GE(snapCap.samplePosition, 10000ULL + maxExtraFrames - 1ULL);
        NUDDC_EXPECT_LT(snapCap.samplePosition, 14800ULL);
    }

    tracker.ResetPositionTracking();
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 4U);
    ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 10000ULL);
    ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, staleQpc);
    const TimingSnapshot snap1 = tracker.ReadInterpolatedPosition(shm.hdr, 48000U);
    NUDDC_EXPECT_LE(snap1.samplePosition, 11536ULL);
    NUDDC_EXPECT_GE(snap1.samplePosition, 11535ULL);

    /* Backward jump in PresentedFrames must be clamped monotonically */
    ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 12000ULL);
    ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, now);
    const TimingSnapshot snap2 = tracker.ReadInterpolatedPosition(shm.hdr, 48000U);
    NUDDC_EXPECT_GE(snap2.samplePosition, snap1.samplePosition);

    /* ResetPositionTracking allows fresh playback starting from 0 */
    tracker.ResetPositionTracking();
    ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 0ULL);
    ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, 0ULL);
    const TimingSnapshot snap3 = tracker.ReadInterpolatedPosition(shm.hdr, 48000U);
    NUDDC_EXPECT_EQ(snap3.samplePosition, 0ULL);

    /* Concurrent writer stress with TimingSeq seqlock: verify monotonicity never breaks */
    std::atomic<bool> stopWriter{false};
    std::thread writer([&]() {
        uint64_t presented = 0ULL;
        uint32_t seq = 0U;
        for (int i = 0; i < 4000 && !stopWriter.load(std::memory_order_relaxed); ++i) {
            LARGE_INTEGER t{};
            QueryPerformanceCounter(&t);
            presented += 192ULL;
            ShmStoreRelease32(&shm.hdr->Consumer.TimingSeq, seq + 1U);
            std::atomic_signal_fence(std::memory_order_release);
            ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, presented);
            ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, static_cast<uint64_t>(t.QuadPart));
            ShmStoreRelease32(&shm.hdr->Consumer.TimingSeq, seq + 2U);
            seq += 2U;
        }
    });

    uint64_t prevPos = 0ULL;
    for (int i = 0; i < 2000; ++i) {
        const TimingSnapshot s = tracker.ReadInterpolatedPosition(shm.hdr, 48000U);
        NUDDC_EXPECT_GE(s.samplePosition, prevPos);
        prevPos = s.samplePosition;
    }
    stopWriter.store(true, std::memory_order_relaxed);
    writer.join();

    /* Frozen odd TimingSeq must fall back safely without torn extrapolation */
    tracker.ResetPositionTracking();
    ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 50000ULL);
    ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, staleQpc);
    ShmStoreRelease32(&shm.hdr->Consumer.TimingSeq, 7U); /* odd = writer in progress */
    const TimingSnapshot snapOdd = tracker.ReadInterpolatedPosition(shm.hdr, 48000U);
    NUDDC_EXPECT_EQ(snapOdd.samplePosition, 50000ULL);
    ShmStoreRelease32(&shm.hdr->Consumer.TimingSeq, 8U);
}

NUDDC_TEST(MmcssAudioThreadStartStopRestartAndOutputReadyContract) {
    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);

    HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    NUDDC_ASSERT_TRUE(hNotify != nullptr);

    constexpr uint32_t kBlockFrames = 256U;
    std::vector<int32_t> buf0L(kBlockFrames, 0), buf1L(kBlockFrames, 0);
    std::vector<int32_t> buf0R(kBlockFrames, 0), buf1R(kBlockFrames, 0);

    MmcssAudioThread worker;
    LiveHostFixture fx{};
    fx.thread                = &worker;
    fx.ch0[0]                = buf0L.data();
    fx.ch0[1]                = buf1L.data();
    fx.ch1[0]                = buf0R.data();
    fx.ch1[1]                = buf1R.data();
    fx.blockFrames           = kBlockFrames;
    fx.callDoubleOutputReady = true;
    g_liveFixture            = &fx;

    MmcssThreadConfig cfg{};
    cfg.shmHeader              = shm.hdr;
    cfg.ringBase               = shm.ring;
    cfg.ringCapacityFrames     = NUDDC_RING_CAPACITY_FRAMES;
    cfg.asioBufferFrames       = kBlockFrames;
    cfg.sampleRateHz           = 48000U;
    cfg.initialUrbMs           = 4U;
    cfg.hNotifyEvent           = hNotify;
    cfg.channelBuffers[0][0]   = buf0L.data();
    cfg.channelBuffers[0][1]   = buf1L.data();
    cfg.channelBuffers[1][0]   = buf0R.data();
    cfg.channelBuffers[1][1]   = buf1R.data();
    cfg.callbacks.bufferSwitch = &MockBufferSwitch;
    cfg.useTimeInfo            = false;
    cfg.interleaveFn           = ResolvePcmS32InterleaverForMode(NUDDC_SIMD_SSE2);
    cfg.initialWriteFrameIndex = 0ULL;

    /* Phase 1: Start with double outputReady() + off-thread outputReady() + live SIMD toggle */
    NUDDC_ASSERT_TRUE(worker.Start(cfg));
    NUDDC_EXPECT_TRUE(worker.IsRunning());

    constexpr uint32_t kTargetBlocks = 24U;
    constexpr uint64_t kTargetFrames = static_cast<uint64_t>(kTargetBlocks) * kBlockFrames;
    uint64_t consumed = 0ULL;
    uint64_t mismatch = 0ULL;
    const uint64_t tStart = GetTickCount64();

    while (consumed < kTargetFrames && (GetTickCount64() - tStart) < 5000ULL) {
        /* Off-thread outputReady() must be ignored without corrupting ring */
        worker.OnHostOutputReady();

        /* Toggle live SIMD SSE2 -> AVX2 -> SSE2_NT -> NOSIMD -> SSE2 mid-stream */
        if ((consumed / kBlockFrames) == 4U) {
            ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode, NUDDC_SIMD_AVX2);
            ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 2U);
        } else if ((consumed / kBlockFrames) == 9U) {
            ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode, NUDDC_SIMD_SSE2_NT);
            ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 3U);
        } else if ((consumed / kBlockFrames) == 14U) {
            ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode, NUDDC_SIMD_NOSIMD);
            ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 4U);
        } else if ((consumed / kBlockFrames) == 19U) {
            ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode, NUDDC_SIMD_SSE2);
            ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 5U);
        }

        const uint64_t w = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
        if (w > consumed) {
            const uint64_t avail = w - consumed;
            const uint64_t rem = kTargetFrames - consumed;
            const uint64_t cap = (avail < rem) ? avail : rem;
            const uint32_t take = (cap > 192ULL) ? 192U : static_cast<uint32_t>(cap);
            for (uint32_t i = 0; i < take; ++i) {
                const uint64_t f = consumed + i;
                const uint32_t pos = static_cast<uint32_t>(f & NUDDC_RING_MASK);
                if (shm.ring[pos * 2U] != SampleL(static_cast<uint32_t>(f)) ||
                    shm.ring[pos * 2U + 1U] != SampleR(static_cast<uint32_t>(f))) {
                    ++mismatch;
                }
            }
            consumed += take;
            LARGE_INTEGER q{};
            QueryPerformanceCounter(&q);
            ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, consumed);
            ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, consumed);
            ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, consumed);
            ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, static_cast<uint64_t>(q.QuadPart));
            SetEvent(hNotify);
        } else {
            SetEvent(hNotify);
            Sleep(1);
        }
    }

    worker.Stop();
    NUDDC_EXPECT_FALSE(worker.IsRunning());
    NUDDC_EXPECT_EQ(consumed, kTargetFrames);
    NUDDC_EXPECT_EQ(mismatch, 0ULL);
    /* Verify at most 1:1 commit per bufferSwitch (double outputReady() did NOT double-commit!).
       Note: an in-flight callback interrupted mid-flight by Stop() skips CommitBufferBlock()
       once m_running becomes false (A7), so blocksDone is either fired or fired - 1. */
    const uint64_t blocksDone = ShmLoadAcquire64(&shm.hdr->Producer.ProducerBlocksDone);
    const uint64_t fired      = static_cast<uint64_t>(fx.callbacksFired.load(std::memory_order_acquire));
    NUDDC_EXPECT_GE(blocksDone, static_cast<uint64_t>(kTargetBlocks));
    NUDDC_EXPECT_LE(blocksDone, fired);
    NUDDC_EXPECT_LE(fired, blocksDone + 1ULL);

    /* Phase 2: Restart with TimeInfo-only callback (bufferSwitch == nullptr) and no outputReady() */
    ShmStoreRelease64(&shm.hdr->Producer.WriteFrameIndex, 0ULL);
    ShmStoreRelease64(&shm.hdr->Producer.ProducerBlocksDone, 0ULL);
    ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, 0ULL);
    ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, 0ULL);
    ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 0ULL);
    ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, 0ULL);
    ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);

    fx.producedSeq.store(0U, std::memory_order_relaxed);
    fx.timeInfoCallbacksFired.store(0U, std::memory_order_relaxed);
    fx.lastTimeInfoPos.store(0ULL, std::memory_order_relaxed);
    fx.timeInfoMonotonicViolated.store(false, std::memory_order_relaxed);
    fx.lastTimeInfoFlags.store(0U, std::memory_order_relaxed);
    fx.timeInfoSpeedOrFlagsInvalid.store(false, std::memory_order_relaxed);
    fx.callDoubleOutputReady = false;

    cfg.callbacks.bufferSwitch         = nullptr;
    cfg.callbacks.bufferSwitchTimeInfo = &MockBufferSwitchTimeInfo;
    cfg.useTimeInfo                    = false; /* Worker must still invoke bufferSwitchTimeInfo! */

    NUDDC_ASSERT_TRUE(worker.Start(cfg));

    consumed = 0ULL;
    mismatch = 0ULL;
    const uint64_t tStart2 = GetTickCount64();
    while (consumed < 2048ULL && (GetTickCount64() - tStart2) < 5000ULL) {
        const uint64_t w = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
        if (w > consumed) {
            const uint64_t avail = w - consumed;
            const uint64_t rem = 2048ULL - consumed;
            const uint64_t cap = (avail < rem) ? avail : rem;
            const uint32_t take = (cap > 256ULL) ? 256U : static_cast<uint32_t>(cap);
            for (uint32_t i = 0; i < take; ++i) {
                const uint64_t f = consumed + i;
                const uint32_t pos = static_cast<uint32_t>(f & NUDDC_RING_MASK);
                if (shm.ring[pos * 2U] != SampleL(static_cast<uint32_t>(f)) ||
                    shm.ring[pos * 2U + 1U] != SampleR(static_cast<uint32_t>(f))) {
                    ++mismatch;
                }
            }
            consumed += take;
            LARGE_INTEGER q{};
            QueryPerformanceCounter(&q);
            ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, consumed);
            ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, consumed);
            ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, consumed);
            ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, static_cast<uint64_t>(q.QuadPart));
            SetEvent(hNotify);
        } else {
            SetEvent(hNotify);
            Sleep(1);
        }
    }

    NUDDC_EXPECT_EQ(consumed, 2048ULL);
    NUDDC_EXPECT_EQ(mismatch, 0ULL);
    NUDDC_EXPECT_GE(fx.timeInfoCallbacksFired.load(std::memory_order_acquire), 8U);
    NUDDC_EXPECT_FALSE(fx.timeInfoMonotonicViolated.load(std::memory_order_acquire));
    NUDDC_EXPECT_FALSE(fx.timeInfoSpeedOrFlagsInvalid.load(std::memory_order_acquire));
    NUDDC_EXPECT_NE(fx.lastTimeInfoFlags.load(std::memory_order_acquire) & static_cast<uint32_t>(kSpeedValid), 0U);

    /* Phase 3: Kernel transitions StreamState -> ERROR; worker must exit cleanly without Stop()
       AND notify host via asioMessage(kAsioResetRequest) (A8) */
    cfg.callbacks.asioMessage = &MockAsioMessage;
    worker.Stop();
    ShmStoreRelease64(&shm.hdr->Producer.WriteFrameIndex, 0ULL);
    ShmStoreRelease64(&shm.hdr->Producer.ProducerBlocksDone, 0ULL);
    ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, 0ULL);
    ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, 0ULL);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 1U);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, 3U);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 10U);
    ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);
    fx.resetRequestsReceived.store(0U, std::memory_order_relaxed);

    NUDDC_ASSERT_TRUE(worker.Start(cfg));
    NUDDC_EXPECT_TRUE(worker.HasThreadHandle());
    NUDDC_EXPECT_FALSE(worker.IsOnWorkerThread());

    /* Verify live URB 1 -> 16 ms & Queue 3 -> 6 updates NotifyThreshold immediately (A1) */
    const uint32_t expectedLow16Q6 = ComputeNotifyLowWaterMark(
        ComputeTargetRingFill(kBlockFrames, 16U, 48000U, NUDDC_RING_CAPACITY_FRAMES, 6U),
        kBlockFrames);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 16U);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, 6U);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 11U);
    SetEvent(hNotify);
    const uint64_t tGrow = GetTickCount64();
    while (ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold) < expectedLow16Q6 &&
           (GetTickCount64() - tGrow) < 2000ULL) {
        Sleep(1);
    }
    NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold), expectedLow16Q6);

    ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_ERROR);
    SetEvent(hNotify);
    const uint64_t tErr = GetTickCount64();
    while (worker.IsRunning() && (GetTickCount64() - tErr) < 2000ULL) {
        Sleep(1);
    }
    NUDDC_EXPECT_FALSE(worker.IsRunning());
    /* Wait briefly for asioMessage(kAsioResetRequest) after MMCSS revert */
    const uint64_t tReset = GetTickCount64();
    while (fx.resetRequestsReceived.load(std::memory_order_acquire) == 0U &&
           (GetTickCount64() - tReset) < 2000ULL) {
        Sleep(1);
    }
    NUDDC_EXPECT_EQ(fx.resetRequestsReceived.load(std::memory_order_acquire), 1U);

    /* Phase 4: Re-entrant Stop() inside bufferSwitch() must NOT deadlock, skip post-callback
       commit, leave HasThreadHandle() cleanable, and allow Start() to recover stale handle (A7) */
    worker.Stop();
    NUDDC_EXPECT_FALSE(worker.HasThreadHandle());
    ShmStoreRelease64(&shm.hdr->Producer.WriteFrameIndex, 0ULL);
    ShmStoreRelease64(&shm.hdr->Producer.ProducerBlocksDone, 0ULL);
    ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, 0ULL);
    ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, 0ULL);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 4U);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, 3U);
    ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);

    fx.callbacksFired.store(0U, std::memory_order_relaxed);
    fx.sawOnWorkerThread.store(false, std::memory_order_relaxed);
    fx.callReentrantStop = true;
    cfg.callbacks.bufferSwitch         = &MockBufferSwitch;
    cfg.callbacks.bufferSwitchTimeInfo = nullptr;
    cfg.useTimeInfo                    = false;
    NUDDC_ASSERT_TRUE(worker.Start(cfg));

    const uint64_t tReent = GetTickCount64();
    while (worker.IsRunning() && (GetTickCount64() - tReent) < 2000ULL) {
        Sleep(1);
    }
    NUDDC_EXPECT_FALSE(worker.IsRunning());
    NUDDC_EXPECT_TRUE(fx.sawOnWorkerThread.load(std::memory_order_acquire));
    /* Re-entrant Stop() aborted before CommitBufferBlock, so 0 blocks committed */
    NUDDC_EXPECT_EQ(ShmLoadAcquire64(&shm.hdr->Producer.ProducerBlocksDone), 0ULL);
    /* Start() must automatically join & close stale m_hThread and succeed cleanly */
    fx.callReentrantStop = false;
    NUDDC_ASSERT_TRUE(worker.Start(cfg));
    NUDDC_EXPECT_TRUE(worker.IsRunning());

    worker.Stop();
    NUDDC_EXPECT_FALSE(worker.HasThreadHandle());
    g_liveFixture = nullptr;
    CloseHandle(hNotify);
}

NUDDC_TEST(AsyncResetRequestSyncStopDeleteAndCrossThreadNoDeadlock) {
    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);

    HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    NUDDC_ASSERT_TRUE(hNotify != nullptr);

    constexpr uint32_t kBlockFrames = 256U;
    std::vector<int32_t> buf0L(kBlockFrames, 0), buf1L(kBlockFrames, 0);
    std::vector<int32_t> buf0R(kBlockFrames, 0), buf1R(kBlockFrames, 0);

    MmcssThreadConfig baseCfg{};
    baseCfg.shmHeader              = shm.hdr;
    baseCfg.ringBase               = shm.ring;
    baseCfg.ringCapacityFrames     = NUDDC_RING_CAPACITY_FRAMES;
    baseCfg.asioBufferFrames       = kBlockFrames;
    baseCfg.sampleRateHz           = 48000U;
    baseCfg.initialUrbMs           = 4U;
    baseCfg.hNotifyEvent           = hNotify;
    baseCfg.channelBuffers[0][0]   = buf0L.data();
    baseCfg.channelBuffers[0][1]   = buf1L.data();
    baseCfg.channelBuffers[1][0]   = buf0R.data();
    baseCfg.channelBuffers[1][1]   = buf1R.data();
    baseCfg.callbacks.bufferSwitch = &MockResetStressBufferSwitch;
    baseCfg.callbacks.asioMessage  = &MockResetStressAsioMessage;
    baseCfg.useTimeInfo            = false;
    baseCfg.interleaveFn           = ResolvePcmS32InterleaverForMode(NUDDC_SIMD_SSE2);
    baseCfg.initialWriteFrameIndex = 0ULL;

    /* (a) Synchronous Stop() + delete worker inside asioMessage(kAsioResetRequest):
       simulates host calling ASIOExit() / IASIO::Release() synchronously -> must NOT deadlock or UAF. */
    {
        HANDLE hResetDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        NUDDC_ASSERT_TRUE(hResetDone != nullptr);

        auto* heapWorker = new MmcssAudioThread();
        ResetStressFixture fx{};
        fx.worker     = heapWorker;
        fx.mode       = ResetTestMode::SyncStopAndDelete;
        fx.hResetDone = hResetDone;
        g_resetStressFixture = &fx;

        ShmStoreRelease64(&shm.hdr->Producer.WriteFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, 0ULL);
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);

        NUDDC_ASSERT_TRUE(heapWorker->Start(baseCfg));
        Sleep(10U);
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_ERROR);
        SetEvent(hNotify);

        const DWORD waitRes = WaitForSingleObject(hResetDone, 3000U);
        NUDDC_EXPECT_EQ(waitRes, static_cast<DWORD>(WAIT_OBJECT_0));
        NUDDC_EXPECT_EQ(fx.resetCount.load(std::memory_order_acquire), 1U);
        NUDDC_EXPECT_FALSE(fx.sawOnWorkerThreadInReset.load(std::memory_order_acquire));
        NUDDC_EXPECT_FALSE(fx.sawHandleAfterStop.load(std::memory_order_acquire));
        NUDDC_EXPECT_TRUE(fx.worker == nullptr);

        if (fx.worker != nullptr) {
            fx.worker->Stop();
            delete fx.worker;
            fx.worker = nullptr;
        }
        g_resetStressFixture = nullptr;
        CloseHandle(hResetDone);
    }

    /* (b) Cross-thread blocking asioMessage(kAsioResetRequest) waiting for another thread to call Stop():
       simulates SendMessage / host-mutex AB-BA deadlock scenario -> Stop() must complete immediately! */
    {
        HANDLE hResetEntered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hUiStopDone   = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hResetDone    = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        NUDDC_ASSERT_TRUE(hResetEntered != nullptr && hUiStopDone != nullptr && hResetDone != nullptr);

        MmcssAudioThread worker;
        ResetStressFixture fx{};
        fx.worker        = &worker;
        fx.mode          = ResetTestMode::CrossThreadBlockUntilStop;
        fx.hResetEntered = hResetEntered;
        fx.hUiStopDone   = hUiStopDone;
        fx.hResetDone    = hResetDone;
        g_resetStressFixture = &fx;

        ShmStoreRelease64(&shm.hdr->Producer.WriteFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, 0ULL);
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);

        NUDDC_ASSERT_TRUE(worker.Start(baseCfg));
        Sleep(10U);
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_ERROR);
        SetEvent(hNotify);

        const DWORD enteredRes = WaitForSingleObject(hResetEntered, 3000U);
        NUDDC_EXPECT_EQ(enteredRes, static_cast<DWORD>(WAIT_OBJECT_0));

        /* Calling Stop() while asioMessage is blocked waiting on hUiStopDone MUST NOT deadlock! */
        worker.Stop();
        NUDDC_EXPECT_FALSE(worker.IsRunning());
        NUDDC_EXPECT_FALSE(worker.HasThreadHandle());

        SetEvent(hUiStopDone);
        const DWORD doneRes = WaitForSingleObject(hResetDone, 3000U);
        NUDDC_EXPECT_EQ(doneRes, static_cast<DWORD>(WAIT_OBJECT_0));
        NUDDC_EXPECT_TRUE(fx.crossThreadUnblocked.load(std::memory_order_acquire));
        NUDDC_EXPECT_FALSE(fx.sawOnWorkerThreadInReset.load(std::memory_order_acquire));
        NUDDC_EXPECT_EQ(fx.resetCount.load(std::memory_order_acquire), 1U);

        g_resetStressFixture = nullptr;
        CloseHandle(hResetEntered);
        CloseHandle(hUiStopDone);
        CloseHandle(hResetDone);
    }

    /* (c) Deferred worker-exit trampoline (simulates Release() hitting 0 inside bufferSwitch()):
       must run AFTER m_workerThreadId is cleared and safely detach & destroy worker with zero UAF. */
    {
        HANDLE hTrampolineDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        NUDDC_ASSERT_TRUE(hTrampolineDone != nullptr);

        auto* deferredWorker = new MmcssAudioThread();
        ResetStressFixture fx{};
        fx.worker                          = deferredWorker;
        fx.hExitTrampolineDone             = hTrampolineDone;
        fx.triggerRequestAsyncStopInSwitch = true;
        g_resetStressFixture               = &fx;

        MmcssThreadConfig cfg = baseCfg;
        cfg.callbacks.asioMessage = nullptr;
        cfg.onWorkerExitFinal     = &MockDeferredExitTrampoline;
        cfg.workerExitCtx         = &fx;

        ShmStoreRelease64(&shm.hdr->Producer.WriteFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, 0ULL);
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);

        NUDDC_ASSERT_TRUE(deferredWorker->Start(cfg));
        const DWORD trampRes = WaitForSingleObject(hTrampolineDone, 3000U);
        NUDDC_EXPECT_EQ(trampRes, static_cast<DWORD>(WAIT_OBJECT_0));
        NUDDC_EXPECT_TRUE(fx.trampolineSawClearedTid.load(std::memory_order_acquire));
        NUDDC_EXPECT_TRUE(fx.worker == nullptr);

        if (fx.worker != nullptr) {
            fx.worker->Stop();
            delete fx.worker;
            fx.worker = nullptr;
        }
        g_resetStressFixture = nullptr;
        CloseHandle(hTrampolineDone);
    }

    CloseHandle(hNotify);
}

NUDDC_TEST(NonRunningKernelStatesExitAndFireResetRequest) {
    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);

    HANDLE hNotify    = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE hResetDone = CreateEventW(nullptr, TRUE,  FALSE, nullptr);
    NUDDC_ASSERT_TRUE(hNotify != nullptr && hResetDone != nullptr);

    constexpr uint32_t kBlockFrames = 256U;
    std::vector<int32_t> buf0L(kBlockFrames, 0), buf1L(kBlockFrames, 0);
    std::vector<int32_t> buf0R(kBlockFrames, 0), buf1R(kBlockFrames, 0);

    MmcssThreadConfig cfg{};
    cfg.shmHeader              = shm.hdr;
    cfg.ringBase               = shm.ring;
    cfg.ringCapacityFrames     = NUDDC_RING_CAPACITY_FRAMES;
    cfg.asioBufferFrames       = kBlockFrames;
    cfg.sampleRateHz           = 48000U;
    cfg.initialUrbMs           = 4U;
    cfg.hNotifyEvent           = hNotify;
    cfg.channelBuffers[0][0]   = buf0L.data();
    cfg.channelBuffers[0][1]   = buf1L.data();
    cfg.channelBuffers[1][0]   = buf0R.data();
    cfg.channelBuffers[1][1]   = buf1R.data();
    cfg.callbacks.bufferSwitch = &MockResetStressBufferSwitch;
    cfg.callbacks.asioMessage  = &MockResetStressAsioMessage;
    cfg.useTimeInfo            = false;
    cfg.interleaveFn           = ResolvePcmS32InterleaverForMode(NUDDC_SIMD_SSE2);
    cfg.initialWriteFrameIndex = 0ULL;

    /* S3 sleep (READY), drain race (STOPPING), plus OPENED / CLOSED / ERROR while m_running == true
       must all exit RunLoop cleanly (no zombie worker) and fire async kAsioResetRequest. */
    const uint32_t abortStates[] = {
        NUDDC_STATE_READY,
        NUDDC_STATE_STOPPING,
        NUDDC_STATE_OPENED,
        NUDDC_STATE_CLOSED,
        NUDDC_STATE_ERROR
    };

    MmcssAudioThread worker;
    for (uint32_t targetState : abortStates) {
        ResetEvent(hResetDone);
        ResetStressFixture fx{};
        fx.worker     = &worker;
        fx.mode       = ResetTestMode::CountOnly;
        fx.hResetDone = hResetDone;
        g_resetStressFixture = &fx;

        ShmStoreRelease64(&shm.hdr->Producer.WriteFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Producer.ProducerBlocksDone, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, 0ULL);
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);

        NUDDC_ASSERT_TRUE(worker.Start(cfg));
        const uint64_t tRun = GetTickCount64();
        while (fx.switchCount.load(std::memory_order_acquire) == 0U &&
               (GetTickCount64() - tRun) < 2000ULL) {
            Sleep(1U);
        }

        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, targetState);
        SetEvent(hNotify);

        const uint64_t tExit = GetTickCount64();
        while (worker.IsRunning() && (GetTickCount64() - tExit) < 2000ULL) {
            Sleep(1U);
        }
        NUDDC_EXPECT_FALSE(worker.IsRunning());

        const DWORD waitRes = WaitForSingleObject(hResetDone, 2000U);
        NUDDC_EXPECT_EQ(waitRes, static_cast<DWORD>(WAIT_OBJECT_0));
        NUDDC_EXPECT_EQ(fx.resetCount.load(std::memory_order_acquire), 1U);
        NUDDC_EXPECT_FALSE(fx.sawOnWorkerThreadInReset.load(std::memory_order_acquire));

        worker.Stop();
        NUDDC_EXPECT_FALSE(worker.HasThreadHandle());
        g_resetStressFixture = nullptr;
    }

    CloseHandle(hResetDone);
    CloseHandle(hNotify);
}

NUDDC_TEST(MmcssAudioThreadSuspendedParksUntilD0EntryResumeOrStop) {
    /* S3 2-stage resume verification:
     *   Part A: RUNNING -> SUSPENDED parks quietly with 0 kAsioResetRequest and 0 callbacks
     *           until D0Entry transitions SUSPENDED -> READY + SetEvent(hNotify), which then
     *           fires exactly 1 async kAsioResetRequest.
     *   Part B: RUNNING -> SUSPENDED followed by explicit worker.Stop() exits cleanly with
     *           0 spurious kAsioResetRequest.
     */
    constexpr uint32_t kBufFrames = 256U;
    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);

    std::vector<int32_t> buf0L(kBufFrames, 0), buf1L(kBufFrames, 0);
    std::vector<int32_t> buf0R(kBufFrames, 0), buf1R(kBufFrames, 0);
    HANDLE hNotify    = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE hResetDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    NUDDC_ASSERT_TRUE(hNotify != nullptr && hResetDone != nullptr);

    MmcssThreadConfig cfg{};
    cfg.shmHeader              = shm.hdr;
    cfg.ringBase               = shm.ring;
    cfg.ringCapacityFrames     = NUDDC_RING_CAPACITY_FRAMES;
    cfg.sampleRateHz           = 48000U;
    cfg.asioBufferFrames       = kBufFrames;
    cfg.initialUrbMs           = 4U;
    cfg.hNotifyEvent           = hNotify;
    cfg.channelBuffers[0][0]   = buf0L.data();
    cfg.channelBuffers[0][1]   = buf1L.data();
    cfg.channelBuffers[1][0]   = buf0R.data();
    cfg.channelBuffers[1][1]   = buf1R.data();
    cfg.callbacks.bufferSwitch = &MockResetStressBufferSwitch;
    cfg.callbacks.asioMessage  = &MockResetStressAsioMessage;
    cfg.useTimeInfo            = false;
    cfg.interleaveFn           = ResolvePcmS32InterleaverForMode(NUDDC_SIMD_SSE2);
    cfg.initialWriteFrameIndex = 0ULL;

    /* Part A: Suspend -> Park -> D0Entry READY -> Reset */
    {
        MmcssAudioThread worker;
        ResetEvent(hResetDone);
        ResetStressFixture fx{};
        fx.worker     = &worker;
        fx.mode       = ResetTestMode::CountOnly;
        fx.hResetDone = hResetDone;
        g_resetStressFixture = &fx;

        ShmStoreRelease64(&shm.hdr->Producer.WriteFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Producer.ProducerBlocksDone, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, 0ULL);
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);

        NUDDC_ASSERT_TRUE(worker.Start(cfg));
        const uint64_t tRun = GetTickCount64();
        while (fx.switchCount.load(std::memory_order_acquire) == 0U &&
               (GetTickCount64() - tRun) < 2000ULL) {
            Sleep(1U);
        }

        /* Enter S3 suspend */
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_SUSPENDED);
        SetEvent(hNotify);
        Sleep(30U);
        const uint32_t switchesAfterPark = fx.switchCount.load(std::memory_order_acquire);
        Sleep(120U);

        NUDDC_EXPECT_TRUE(worker.IsRunning());
        NUDDC_EXPECT_EQ(fx.resetCount.load(std::memory_order_acquire), 0U);
        NUDDC_EXPECT_EQ(fx.switchCount.load(std::memory_order_acquire), switchesAfterPark);

        /* Simulate D0Entry resume completion */
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_READY);
        SetEvent(hNotify);

        const uint64_t tExit = GetTickCount64();
        while (worker.IsRunning() && (GetTickCount64() - tExit) < 2000ULL) {
            Sleep(1U);
        }
        NUDDC_EXPECT_FALSE(worker.IsRunning());
        NUDDC_EXPECT_EQ(WaitForSingleObject(hResetDone, 2000U), static_cast<DWORD>(WAIT_OBJECT_0));
        NUDDC_EXPECT_EQ(fx.resetCount.load(std::memory_order_acquire), 1U);
        NUDDC_EXPECT_FALSE(fx.sawOnWorkerThreadInReset.load(std::memory_order_acquire));

        worker.Stop();
        NUDDC_EXPECT_FALSE(worker.HasThreadHandle());
        g_resetStressFixture = nullptr;
    }

    /* Part B: Suspend -> Explicit Stop() exits cleanly with 0 resets */
    {
        MmcssAudioThread worker;
        ResetEvent(hResetDone);
        ResetStressFixture fx{};
        fx.worker     = &worker;
        fx.mode       = ResetTestMode::CountOnly;
        fx.hResetDone = hResetDone;
        g_resetStressFixture = &fx;

        ShmStoreRelease64(&shm.hdr->Producer.WriteFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Producer.ProducerBlocksDone, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, 0ULL);
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);

        NUDDC_ASSERT_TRUE(worker.Start(cfg));
        Sleep(20U);
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_SUSPENDED);
        SetEvent(hNotify);
        Sleep(40U);
        NUDDC_EXPECT_TRUE(worker.IsRunning());

        worker.Stop();
        NUDDC_EXPECT_FALSE(worker.HasThreadHandle());
        NUDDC_EXPECT_EQ(fx.resetCount.load(std::memory_order_acquire), 0U);
        g_resetStressFixture = nullptr;
    }

    CloseHandle(hResetDone);
    CloseHandle(hNotify);
}

NUDDC_TEST(MmcssAudioThreadCacheLineIsolation) {
    constexpr auto off = MmcssAudioThread::GetCacheLineOffsets();

    static_assert(alignof(MmcssAudioThread) == 64U, "MmcssAudioThread alignment must be 64B");
    static_assert((off.inBufferSwitch % 64U) == 0U, "m_inBufferSwitch must be 64B-aligned");
    static_assert((off.lastReportedSamplePos % 64U) == 0U, "m_lastReportedSamplePos must be 64B-aligned");
    static_assert((off.running / 64U) != (off.inBufferSwitch / 64U),
                  "m_running and m_inBufferSwitch must not false-share a 64B cache line");
    static_assert((off.workerThreadId / 64U) != (off.inBufferSwitch / 64U),
                  "m_workerThreadId and m_inBufferSwitch must not false-share a 64B cache line");
    static_assert((off.inBufferSwitch / 64U) == (off.blocksDone / 64U),
                  "Worker hot fields must live on a single dedicated 64B cache line");
    static_assert((off.blocksDone / 64U) != (off.lastReportedSamplePos / 64U),
                  "Worker state and m_lastReportedSamplePos must be on distinct 64B cache lines");

    NUDDC_EXPECT_EQ(alignof(MmcssAudioThread), static_cast<size_t>(64U));
    NUDDC_EXPECT_EQ(off.inBufferSwitch % 64U, static_cast<size_t>(0U));
    NUDDC_EXPECT_EQ(off.lastReportedSamplePos % 64U, static_cast<size_t>(0U));
    NUDDC_EXPECT_NE(off.running / 64U, off.inBufferSwitch / 64U);
    NUDDC_EXPECT_NE(off.workerThreadId / 64U, off.inBufferSwitch / 64U);
    NUDDC_EXPECT_EQ(off.inBufferSwitch / 64U, off.blocksDone / 64U);
    NUDDC_EXPECT_NE(off.blocksDone / 64U, off.lastReportedSamplePos / 64U);

    MmcssAudioThread stackWorker;
    NUDDC_EXPECT_EQ(reinterpret_cast<uintptr_t>(&stackWorker) % 64U, static_cast<uintptr_t>(0U));
    auto* heapWorker = new MmcssAudioThread();
    NUDDC_EXPECT_EQ(reinterpret_cast<uintptr_t>(heapWorker) % 64U, static_cast<uintptr_t>(0U));
    delete heapWorker;
}

NUDDC_TEST(CompactRing16kWrapAroundAndZeroStalls) {
    constexpr uint32_t kCompactCap  = 16384U;
    constexpr uint32_t kCompactMask = kCompactCap - 1U;
    constexpr uint32_t kBlockFrames = 1024U;

    /* Verify Option A compact-ring ComputeTargetRingFill invariants (zero live-ABX clamping) */
    {
        const uint32_t t48Q3 = ComputeTargetRingFill(1024U, 8U, 48000U, kCompactCap, 3U);
        const uint32_t l48Q3 = ComputeNotifyLowWaterMark(t48Q3, 1024U);
        NUDDC_EXPECT_EQ(t48Q3 % 8U, 0U);
        NUDDC_EXPECT_GE(t48Q3, 2048U);
        NUDDC_EXPECT_LE(t48Q3, kCompactCap / 2U);
        NUDDC_EXPECT_EQ(l48Q3, t48Q3 - 1024U);

        /* Worst-case 48 kHz live ABX 16 ms x Q6 fits completely inside 16k compact ring */
        const uint32_t t48Q6 = ComputeTargetRingFill(1024U, 16U, 48000U, kCompactCap, 6U);
        const uint32_t l48Q6 = ComputeNotifyLowWaterMark(t48Q6, 1024U);
        NUDDC_EXPECT_GE(l48Q6, 4608U + 16U);
        NUDDC_EXPECT_LE(t48Q6, kCompactCap / 2U);
        NUDDC_EXPECT_EQ(l48Q6, t48Q6 - 1024U);

        /* 384 kHz buf=4096 2 ms x Q4 fits completely inside 16k compact ring */
        const uint32_t t384Q4 = ComputeTargetRingFill(4096U, 2U, 384000U, kCompactCap, 4U);
        const uint32_t l384Q4 = ComputeNotifyLowWaterMark(t384Q4, 4096U);
        NUDDC_EXPECT_EQ(t384Q4, 8192U);
        NUDDC_EXPECT_EQ(l384Q4, 4096U);
        NUDDC_EXPECT_GE(l384Q4, 3072U + 16U);

        /* 96 kHz buf=2048 16 ms x Q6 fits completely inside 32k compact ring */
        const uint32_t t96Q6 = ComputeTargetRingFill(2048U, 16U, 96000U, 32768U, 6U);
        const uint32_t l96Q6 = ComputeNotifyLowWaterMark(t96Q6, 2048U);
        NUDDC_EXPECT_GE(l96Q6, 9216U + 16U);
        NUDDC_EXPECT_LE(t96Q6, 16384U);
    }

    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);
    shm.hdr->Meta.RingCapacityFrames   = kCompactCap;
    shm.hdr->Meta.RingMask             = kCompactMask;
    shm.hdr->Meta.SampleRateHz         = 48000U;
    shm.hdr->Meta.AsioBufferFrames     = kBlockFrames;
    shm.hdr->Consumer.ActiveUrbMs      = 8U;
    shm.hdr->Consumer.ActiveQueueCount = 3U;
    shm.hdr->Consumer.ActiveTuningGen  = 1U;
    shm.hdr->Consumer.StreamState      = NUDDC_STATE_RUNNING;

    /* Fill unused upper ring frames [16384..65535] with canary to prove zero writes past 16k */
    for (uint32_t f = kCompactCap; f < NUDDC_RING_CAPACITY_FRAMES; ++f) {
        shm.ring[static_cast<size_t>(f) * 2U]      = kCanary;
        shm.ring[static_cast<size_t>(f) * 2U + 1U] = kCanary;
    }

    HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    NUDDC_ASSERT_TRUE(hNotify != nullptr);

    std::vector<int32_t> buf0L(kBlockFrames, 0), buf1L(kBlockFrames, 0);
    std::vector<int32_t> buf0R(kBlockFrames, 0), buf1R(kBlockFrames, 0);

    MmcssAudioThread worker;
    LiveHostFixture fx{};
    fx.thread                = &worker;
    fx.ch0[0]                = buf0L.data();
    fx.ch0[1]                = buf1L.data();
    fx.ch1[0]                = buf0R.data();
    fx.ch1[1]                = buf1R.data();
    fx.blockFrames           = kBlockFrames;
    fx.callDoubleOutputReady = false;
    g_liveFixture            = &fx;

    MmcssThreadConfig cfg{};
    cfg.shmHeader              = shm.hdr;
    cfg.ringBase               = shm.ring;
    cfg.ringCapacityFrames     = kCompactCap;
    cfg.asioBufferFrames       = kBlockFrames;
    cfg.sampleRateHz           = 48000U;
    cfg.initialUrbMs           = 8U;
    cfg.initialQueueCount      = 3U;
    cfg.hNotifyEvent           = hNotify;
    cfg.channelBuffers[0][0]   = buf0L.data();
    cfg.channelBuffers[0][1]   = buf1L.data();
    cfg.channelBuffers[1][0]   = buf0R.data();
    cfg.channelBuffers[1][1]   = buf1R.data();
    cfg.callbacks.bufferSwitch = &MockBufferSwitch;
    cfg.useTimeInfo            = false;
    cfg.interleaveFn           = ResolvePcmS32InterleaverForMode(NUDDC_SIMD_SSE2);
    cfg.initialWriteFrameIndex = 0ULL;

    NUDDC_ASSERT_TRUE(worker.Start(cfg));

    /* Stream 49,152 frames = 48 blocks = 3 full wrap-arounds of the 16,384-frame compact ring */
    constexpr uint64_t kTargetFrames = static_cast<uint64_t>(kCompactCap) * 3ULL;
    uint64_t submitted = 0ULL;
    uint64_t readIdx   = 0ULL;
    uint64_t mismatch  = 0ULL;
    bool     grewTo16Q6 = false;
    const uint64_t tStart = GetTickCount64();

    while (submitted < kTargetFrames && (GetTickCount64() - tStart) < 5000ULL) {
        if (!grewTo16Q6 && submitted >= static_cast<uint64_t>(kCompactCap)) {
            grewTo16Q6 = true;
            ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 16U);
            ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, 6U);
            ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 2U);
            SetEvent(hNotify);
        }

        const uint64_t w = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
        if (w > submitted) {
            const uint64_t avail = w - submitted;
            const uint64_t rem   = kTargetFrames - submitted;
            const uint64_t cap   = (avail < rem) ? avail : rem;
            const uint32_t chunk = grewTo16Q6 ? 768U : 384U;
            const uint32_t take  = (cap > static_cast<uint64_t>(chunk))
                ? chunk
                : static_cast<uint32_t>(cap);

            /* Verify frames BEFORE advancing ReadFrameIndex (models Zero-Copy DMA safety) */
            for (uint32_t i = 0U; i < take; ++i) {
                const uint64_t f   = submitted + i;
                const uint32_t pos = static_cast<uint32_t>(f & kCompactMask);
                if (shm.ring[static_cast<size_t>(pos) * 2U]      != SampleL(static_cast<uint32_t>(f)) ||
                    shm.ring[static_cast<size_t>(pos) * 2U + 1U] != SampleR(static_cast<uint32_t>(f))) {
                    ++mismatch;
                }
            }

            /* Lag ReadFrameIndex behind SubmittedFrameIndex by 1 URB to stress freeFrames check */
            readIdx    = submitted;
            submitted += take;
            LARGE_INTEGER q{};
            QueryPerformanceCounter(&q);
            ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, submitted);
            ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, readIdx);
            ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, readIdx);
            ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, static_cast<uint64_t>(q.QuadPart));

            MemoryBarrier();
            const uint32_t prodFlags = ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags);
            const uint32_t lowWater  = ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold);
            const uint64_t curW      = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
            const uint64_t pending   = (curW >= submitted) ? (curW - submitted) : 0ULL;
            if ((prodFlags & NUDDC_PROD_FLAG_WAITING) != 0U && pending <= static_cast<uint64_t>(lowWater)) {
                SetEvent(hNotify);
            }
        } else {
            if ((ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags) & NUDDC_PROD_FLAG_WAITING) != 0U) {
                SetEvent(hNotify);
            }
            Sleep(1U);
        }
    }

    /* Advance final ReadFrameIndex and let worker enter Dekker wait on single hNotifyEvent */
    ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, submitted);
    const uint64_t tWaitArm = GetTickCount64();
    while ((ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags) & NUDDC_PROD_FLAG_WAITING) == 0U &&
           (GetTickCount64() - tWaitArm) < 1000ULL) {
        Sleep(1U);
    }
    Sleep(5U);

    /* Verify single-event Stop() wakes WaitForSingleObject(hNotifyEvent) immediately (< 200 ms) */
    const uint64_t tStop = GetTickCount64();
    worker.Stop();
    const uint64_t stopElapsedMs = GetTickCount64() - tStop;

    NUDDC_EXPECT_FALSE(worker.IsRunning());
    NUDDC_EXPECT_LT(stopElapsedMs, 200ULL);
    NUDDC_EXPECT_EQ(submitted, kTargetFrames);
    NUDDC_EXPECT_EQ(mismatch, 0ULL);

    const uint32_t expectedLow16Q6 = ComputeNotifyLowWaterMark(
        ComputeTargetRingFill(kBlockFrames, 16U, 48000U, kCompactCap, 6U),
        kBlockFrames);
    NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold), expectedLow16Q6);

    /* Prove compact-ring worker never wrote a single sample past frame 16,383 */
    uint64_t canaryCorrupted = 0ULL;
    for (uint32_t f = kCompactCap; f < NUDDC_RING_CAPACITY_FRAMES; ++f) {
        if (shm.ring[static_cast<size_t>(f) * 2U]      != kCanary ||
            shm.ring[static_cast<size_t>(f) * 2U + 1U] != kCanary) {
            ++canaryCorrupted;
        }
    }
    NUDDC_EXPECT_EQ(canaryCorrupted, 0ULL);

    g_liveFixture = nullptr;
    CloseHandle(hNotify);
}

NUDDC_TEST(ApplyThreadCpuAffinityHardPinAndProcessMaskRestore) {
    DWORD_PTR procMask = 0;
    DWORD_PTR sysMask  = 0;
    NUDDC_ASSERT_TRUE(GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) != FALSE);
    NUDDC_ASSERT_TRUE(procMask != 0);

    std::vector<uint32_t> allowedCpus;
    constexpr uint32_t kMaxMaskBits = static_cast<uint32_t>(sizeof(DWORD_PTR) * 8U);
    for (uint32_t cpu = 0U; cpu < kMaxMaskBits && allowedCpus.size() < 2U; ++cpu) {
        if ((procMask & (static_cast<DWORD_PTR>(1) << cpu)) != 0) {
            allowedCpus.push_back(cpu);
        }
    }
    NUDDC_ASSERT_TRUE(!allowedCpus.empty());

    std::atomic<bool> okPinA{false};
    std::atomic<bool> okMaskA{false};
    std::atomic<bool> okPinB{true};
    std::atomic<bool> okMaskB{true};
    std::atomic<bool> okRestore{false};
    std::atomic<bool> okRestoreMask{false};

    std::thread worker([&]() {
        HANDLE hSelf = GetCurrentThread();
        uint32_t applied = 0xFFFFFFFFU;

        const uint32_t cpuA = allowedCpus[0];
        const bool pinnedA = ApplyThreadCpuAffinity(hSelf, cpuA, applied);
        okPinA.store(pinnedA && applied == cpuA, std::memory_order_release);
        const DWORD_PTR prevAfterA = SetThreadAffinityMask(hSelf, procMask);
        okMaskA.store(prevAfterA == (static_cast<DWORD_PTR>(1) << cpuA), std::memory_order_release);

        /* Re-pin to cpuA then live-switch directly to cpuB (if >= 2 CPUs available) */
        (void)ApplyThreadCpuAffinity(hSelf, cpuA, applied);
        if (allowedCpus.size() >= 2U) {
            const uint32_t cpuB = allowedCpus[1];
            const bool pinnedB = ApplyThreadCpuAffinity(hSelf, cpuB, applied);
            okPinB.store(pinnedB && applied == cpuB, std::memory_order_release);
            const DWORD_PTR prevAfterB = SetThreadAffinityMask(hSelf, procMask);
            okMaskB.store(prevAfterB == (static_cast<DWORD_PTR>(1) << cpuB), std::memory_order_release);
            (void)ApplyThreadCpuAffinity(hSelf, cpuB, applied);
        }

        /* Explicit NUDDC_CPU_UNCHANGED must cleanly restore full procMask */
        const bool restored = ApplyThreadCpuAffinity(hSelf, NUDDC_CPU_UNCHANGED, applied);
        okRestore.store(restored, std::memory_order_release);
        const DWORD_PTR prevAfterRestore = SetThreadAffinityMask(hSelf, procMask);
        okRestoreMask.store(prevAfterRestore == procMask, std::memory_order_release);
    });
    worker.join();

    NUDDC_EXPECT_TRUE(okPinA.load(std::memory_order_acquire));
    NUDDC_EXPECT_TRUE(okMaskA.load(std::memory_order_acquire));
    NUDDC_EXPECT_TRUE(okPinB.load(std::memory_order_acquire));
    NUDDC_EXPECT_TRUE(okMaskB.load(std::memory_order_acquire));
    NUDDC_EXPECT_TRUE(okRestore.load(std::memory_order_acquire));
    NUDDC_EXPECT_TRUE(okRestoreMask.load(std::memory_order_acquire));
}

NUDDC_TEST(Buffer8192TargetFillAndCompactRingHeadroom) {
    /*
     * 4-A regression: verify 8192-frame ASIO blocks compute valid non-underrunning
     * targetFill and lowWaterMark across 44.1..384 kHz with both compact (32768)
     * and full (65536) rings, leaving >= 1 full 8192-frame block before wakeup.
     */
    const uint32_t rates[] = { 44100U, 48000U, 88200U, 96000U, 176400U, 192000U, 352800U, 384000U };
    for (uint32_t rateHz : rates) {
        const uint32_t urbMs = (rateHz >= 352800U) ? 2U : 16U;
        const uint32_t q     = 3U;
        const uint32_t cap   = (rateHz <= 48000U || rateHz >= 352800U) ? 32768U : 65536U;
        const uint32_t fill  = ComputeTargetRingFill(8192U, urbMs, rateHz, cap, q);
        const uint32_t low   = ComputeNotifyLowWaterMark(fill, 8192U);
        const uint32_t usbInFlight = static_cast<uint32_t>(
            (static_cast<uint64_t>(urbMs) * q * rateHz + 999ULL) / 1000ULL);
        NUDDC_EXPECT_GE(fill, 16384U);
        NUDDC_EXPECT_LE(fill, cap / 2U);
        NUDDC_EXPECT_GE(low, 8192U);
        NUDDC_EXPECT_TRUE(low > usbInFlight);
    }
}

NUDDC_TEST(LockFreeWaitingClearPreservesPrimedBitAndGenFastPath) {
    /*
     * Regression: verify MmcssAudioThread clears NUDDC_PROD_FLAG_WAITING via
     * lock-free Release store while preserving NUDDC_PROD_FLAG_PRIMED across wait/wakeup,
     * and wakes promptly on ActiveTuningGen bump.
     */
    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);
    HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    NUDDC_ASSERT_TRUE(hNotify != nullptr);

    ShmStoreRelease32(&shm.hdr->Producer.ProducerFlags, NUDDC_PROD_FLAG_PRIMED);
    ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 8U);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, 3U);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 1U);

    int32_t ch0[2][256]{};
    int32_t ch1[2][256]{};
    MmcssAudioThread worker;
    LiveHostFixture fx{};
    fx.thread = &worker;
    fx.blockFrames = 256U;
    fx.ch0[0] = ch0[0];
    fx.ch0[1] = ch0[1];
    fx.ch1[0] = ch1[0];
    fx.ch1[1] = ch1[1];
    g_liveFixture = &fx;

    MmcssThreadConfig cfg{};
    cfg.shmHeader          = shm.hdr;
    cfg.ringBase           = shm.ring;
    cfg.ringCapacityFrames = NUDDC_RING_CAPACITY_FRAMES;
    cfg.asioBufferFrames   = 256U;
    cfg.sampleRateHz       = 48000U;
    cfg.initialUrbMs       = 8U;
    cfg.initialQueueCount  = 3U;
    cfg.hNotifyEvent       = hNotify;
    cfg.interleaveFn       = &InterleavePcmS32_Sse2;
    cfg.channelBuffers[0][0] = ch0[0];
    cfg.channelBuffers[0][1] = ch0[1];
    cfg.channelBuffers[1][0] = ch1[0];
    cfg.channelBuffers[1][1] = ch1[1];
    cfg.callbacks.bufferSwitch = &MockBufferSwitch;

    NUDDC_ASSERT_TRUE(worker.Start(cfg));

    /* Wait until worker arms WAITING after initial fill */
    const uint64_t t0 = GetTickCount64();
    while ((ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags) & NUDDC_PROD_FLAG_WAITING) == 0U &&
           (GetTickCount64() - t0) < 2000ULL) {
        Sleep(1);
    }
    const uint32_t armedFlags = ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags);
    NUDDC_EXPECT_NE((armedFlags & NUDDC_PROD_FLAG_WAITING), 0U);
    NUDDC_EXPECT_NE((armedFlags & NUDDC_PROD_FLAG_PRIMED), 0U);

    /* Bump ActiveTuningGen to 16ms/Q4 and wake worker */
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 16U);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, 4U);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 2U);
    SetEvent(hNotify);

    const uint32_t expectedLow = ComputeNotifyLowWaterMark(
        ComputeTargetRingFill(256U, 16U, 48000U, NUDDC_RING_CAPACITY_FRAMES, 4U), 256U);
    const uint64_t t1 = GetTickCount64();
    while (ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold) != expectedLow &&
           (GetTickCount64() - t1) < 2000ULL) {
        Sleep(1);
    }
    NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold), expectedLow);

    worker.Stop();
    const uint32_t finalFlags = ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags);
    NUDDC_EXPECT_EQ((finalFlags & NUDDC_PROD_FLAG_WAITING), 0U);
    NUDDC_EXPECT_NE((finalFlags & NUDDC_PROD_FLAG_PRIMED), 0U);

    g_liveFixture = nullptr;
    CloseHandle(hNotify);
}

NUDDC_TEST(ReadInterpolatedPosition10MhzCapExactness) {
    /*
     * Regression: verify 10 MHz fast-path maxExtrapolationTicks cap in
     * ReadInterpolatedPosition tightly bounds stall runaway across all URB lengths
     * (1..16 ms -> cap = max(2*urbMs, 32) ms) with zero 64-bit runtime division.
     */
    const uint32_t urbMsList[] = { 1U, 2U, 4U, 8U, 16U };
    const uint32_t rates[]     = { 44100U, 48000U, 96000U, 192000U, 384000U };

    for (uint32_t urbMs : urbMsList) {
        for (uint32_t rateHz : rates) {
            TestShm shm;
            NUDDC_ASSERT_TRUE(shm.raw != nullptr);
            shm.hdr->Meta.QpcFrequencyHz = 10000000ULL;
            ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, urbMs);
            ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 100000ULL);
            /* Stale QPC 1 second in the past -> must clamp strictly to max(2*urbMs, 32) ms */
            LARGE_INTEGER nowLi{};
            QueryPerformanceCounter(&nowLi);
            const uint64_t staleQpc = (nowLi.QuadPart > 20000000LL)
                ? static_cast<uint64_t>(nowLi.QuadPart - 15000000LL)
                : 1ULL;
            ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, staleQpc);
            ShmStoreRelease32(&shm.hdr->Consumer.TimingSeq, 2U);

            MmcssAudioThread reader;
            const TimingSnapshot snap = reader.ReadInterpolatedPosition(shm.hdr, rateHz);
            const uint32_t expectedCapMs = (2U * urbMs > 32U) ? (2U * urbMs) : 32U;
            const uint64_t expectedMaxExtra =
                (static_cast<uint64_t>(expectedCapMs) * 10000ULL * static_cast<uint64_t>(rateHz)) / 10000000ULL;
            NUDDC_EXPECT_GE(snap.samplePosition, 100000ULL);
            NUDDC_EXPECT_LE(snap.samplePosition, 100000ULL + expectedMaxExtra);
        }
    }
}

NUDDC_TEST(Sse2MonoTemporalPathAndDefaultAsioCpuPinning) {
    /* 1. Verify InterleavePcmS32_Sse2 mono/null temporal path across 64B-aligned + unaligned offsets */
    {
        const uint32_t counts[] = { 0U, 1U, 2U, 3U, 4U, 5U, 7U, 8U, 9U, 15U, 16U, 17U, 65U };
        std::vector<int32_t> src(70U, 0);
        for (uint32_t i = 0U; i < 70U; ++i) {
            src[i] = SampleL(i + 500U);
        }
        auto* alignedDst = static_cast<int32_t*>(_aligned_malloc((70U * 2U + 16U) * sizeof(int32_t), 64U));
        NUDDC_ASSERT_TRUE(alignedDst != nullptr);

        for (uint32_t count : counts) {
            const size_t total = static_cast<size_t>(count) * 2U + 16U;
            for (uint32_t offWords = 4U; offWords < 8U; ++offWords) {
                for (int mode = 0; mode < 3; ++mode) {
                    const int32_t* ch0 = (mode == 0) ? src.data() + 1 : nullptr;
                    const int32_t* ch1 = (mode == 1) ? src.data() + 2 : nullptr;
                    std::vector<int32_t> ref(total, kCanary);
                    for (size_t k = 0U; k < total; ++k) {
                        alignedDst[k] = kCanary;
                    }
                    InterleavePcmS32_Scalar(ref.data() + offWords, ch0, ch1, count);
                    InterleavePcmS32_Sse2(alignedDst + offWords, ch0, ch1, count);
                    NUDDC_EXPECT_EQ(std::memcmp(ref.data(), alignedDst, total * sizeof(int32_t)), 0);
                }
            }
        }
        _aligned_free(alignedDst);
    }

    /* 2. Verify MmcssAudioThread handles RequestedAsioCpu == NUDDC_CPU_UNCHANGED
          (Public Edition generic auto default) and supports live CPU pinning & restore. */
    static_assert(NUDDC_DEFAULT_ASIO_CPU == NUDDC_CPU_UNCHANGED,
                  "Public Edition default ASIO CPU policy must remain auto (NUDDC_CPU_UNCHANGED)");
    DWORD_PTR procMask = 0;
    DWORD_PTR sysMask  = 0;
    NUDDC_ASSERT_TRUE(GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) != FALSE);
    /* Pick the lowest allowed CPU bit inside procMask so live pin+unpin always runs,
       even when the test runner inherits a restricted process affinity mask (e.g. 0xFF0). */
    uint32_t testPinCpu = 0xFFFFFFFFU;
    for (uint32_t bit = 0U; bit < static_cast<uint32_t>(sizeof(DWORD_PTR) * 8U); ++bit) {
        if ((procMask & (static_cast<DWORD_PTR>(1) << bit)) != 0) {
            testPinCpu = bit;
            break;
        }
    }
    const bool canPinTestCpu = (testPinCpu != 0xFFFFFFFFU);

    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);
    HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    NUDDC_ASSERT_TRUE(hNotify != nullptr);

    ShmStoreRelease32(&shm.hdr->Consumer.RequestedAsioCpu, NUDDC_CPU_UNCHANGED);
    ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode, NUDDC_SIMD_SSE2);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 8U);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, 3U);
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 1U);
    ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);
    ShmStoreRelease32(&shm.hdr->Producer.ActiveAsioCpuIndex, 0xFFFFFFFFU);

    int32_t ch0[2][256]{};
    int32_t ch1[2][256]{};
    MmcssAudioThread worker;
    LiveHostFixture fx{};
    fx.thread = &worker;
    fx.blockFrames = 256U;
    fx.ch0[0] = ch0[0];
    fx.ch0[1] = ch0[1];
    fx.ch1[0] = ch1[0];
    fx.ch1[1] = ch1[1];
    fx.processAffinityMask = procMask;
    fx.probeThreadAffinity.store(true, std::memory_order_release);
    g_liveFixture = &fx;

    MmcssThreadConfig cfg{};
    cfg.shmHeader                = shm.hdr;
    cfg.ringBase                 = shm.ring;
    cfg.ringCapacityFrames       = NUDDC_RING_CAPACITY_FRAMES;
    cfg.asioBufferFrames         = 256U;
    cfg.sampleRateHz             = 48000U;
    cfg.initialUrbMs             = 8U;
    cfg.initialQueueCount        = 3U;
    cfg.hNotifyEvent             = hNotify;
    cfg.interleaveFn             = &InterleavePcmS32_Sse2;
    cfg.channelBuffers[0][0]     = ch0[0];
    cfg.channelBuffers[0][1]     = ch0[1];
    cfg.channelBuffers[1][0]     = ch1[0];
    cfg.channelBuffers[1][1]     = ch1[1];
    cfg.callbacks.bufferSwitch   = &MockBufferSwitch;

    NUDDC_ASSERT_TRUE(worker.Start(cfg));

    const uint64_t tInit = GetTickCount64();
    while ((ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex) == 0xFFFFFFFFU ||
            fx.observedThreadAffinityMask.load(std::memory_order_acquire) == 0ULL) &&
           (GetTickCount64() - tInit) < 2000ULL) {
        Sleep(1U);
    }
    const uint32_t initCpu = ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex);
    NUDDC_EXPECT_NE(initCpu, 0xFFFFFFFFU);
    /* Auto default leaves process affinity completely untouched on startup */
    NUDDC_EXPECT_EQ(fx.observedThreadAffinityMask.load(std::memory_order_acquire),
                    static_cast<uint64_t>(procMask));

    if (canPinTestCpu) {
        const uint64_t targetMask = (1ULL << testPinCpu);

        auto consumeAndWake = [&]() {
            const uint64_t w = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
            ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, w);
            ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, w);
            SetEvent(hNotify);
        };

        /* Switch live to testPinCpu, verify both ActiveAsioCpuIndex and actual OS affinity mask */
        fx.observedThreadAffinityMask.store(0ULL, std::memory_order_release);
        ShmStoreRelease32(&shm.hdr->Consumer.RequestedAsioCpu, testPinCpu);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 2U);
        const uint64_t tPin = GetTickCount64();
        while ((ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex) != testPinCpu ||
                fx.observedThreadAffinityMask.load(std::memory_order_acquire) != targetMask) &&
               (GetTickCount64() - tPin) < 2000ULL) {
            consumeAndWake();
            Sleep(1U);
        }
        NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex), testPinCpu);
        NUDDC_EXPECT_EQ(fx.observedThreadAffinityMask.load(std::memory_order_acquire), targetMask);

        /* Switch live back to NUDDC_CPU_UNCHANGED: verify actual OS thread affinity mask restores to procMask */
        fx.observedThreadAffinityMask.store(0ULL, std::memory_order_release);
        ShmStoreRelease32(&shm.hdr->Consumer.RequestedAsioCpu, NUDDC_CPU_UNCHANGED);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 3U);
        const uint64_t expectedMask = static_cast<uint64_t>(procMask);
        const uint64_t tUnpin = GetTickCount64();
        while (fx.observedThreadAffinityMask.load(std::memory_order_acquire) != expectedMask &&
               (GetTickCount64() - tUnpin) < 2000ULL) {
            consumeAndWake();
            Sleep(1U);
        }
        NUDDC_EXPECT_EQ(fx.observedThreadAffinityMask.load(std::memory_order_acquire), expectedMask);
        NUDDC_EXPECT_NE(ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex), 0xFFFFFFFFU);
    }

    worker.Stop();
    g_liveFixture = nullptr;
    CloseHandle(hNotify);
}

NUDDC_TEST(HonestAffinityDecisionRespectsHardProcessMask) {
    /*
     * Regression: verify ApplyThreadCpuAffinity decision logic NEVER falls
     * through to CpuSetOnly (which silently lies about ActiveAsioCpuIndex on Win10)
     * when targetLogicalCpu < maskBits is excluded by hard ProcessAffinityMask.
     */

    /* 1. Restricted process affinity mask scenario: procMask = 0x04 (CPU #2 only), target = CPU #1 */
    {
        const CpuAffinityDecision dSelf = ResolveThreadCpuAffinityDecision(
            /*targetLogicalCpu=*/1U,
            /*cpuCount=*/12U,
            /*hasProcMask=*/true,
            /*procMask=*/0x04ULL,
            /*maskBits=*/64U,
            /*isCurrentThread=*/true,
            /*currentCpu=*/2U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dSelf.plan),
                        static_cast<uint32_t>(CpuAffinityPlan::DisallowedByProcessMask));
        NUDDC_EXPECT_EQ(dSelf.fallbackCpu, 2U);

        /* Remote thread handle (not current thread): falls back to lowest set bit in procMask */
        const CpuAffinityDecision dRemote = ResolveThreadCpuAffinityDecision(
            1U, 12U, true, 0x04ULL, 64U, false, 0U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dRemote.plan),
                        static_cast<uint32_t>(CpuAffinityPlan::DisallowedByProcessMask));
        NUDDC_EXPECT_EQ(dRemote.fallbackCpu, 2U);

        /* Allowed target CPU #2 under procMask = 0x04 -> HardPinAndCpuSet */
        const CpuAffinityDecision dAllowed = ResolveThreadCpuAffinityDecision(
            2U, 12U, true, 0x04ULL, 64U, true, 2U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dAllowed.plan),
                        static_cast<uint32_t>(CpuAffinityPlan::HardPinAndCpuSet));
        NUDDC_EXPECT_EQ(dAllowed.fallbackCpu, 2U);
    }

    /* 2. Multi-bit procMask = 0x18 (CPUs #3 and #4): currentCpu respected if in procMask,
          else lowest allowed bit (#3) returned honestly. */
    {
        const CpuAffinityDecision dCurAllowed = ResolveThreadCpuAffinityDecision(
            1U, 12U, true, 0x18ULL, 64U, true, 4U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dCurAllowed.plan),
                        static_cast<uint32_t>(CpuAffinityPlan::DisallowedByProcessMask));
        NUDDC_EXPECT_EQ(dCurAllowed.fallbackCpu, 4U);

        const CpuAffinityDecision dCurOutside = ResolveThreadCpuAffinityDecision(
            1U, 12U, true, 0x18ULL, 64U, true, 0U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dCurOutside.plan),
                        static_cast<uint32_t>(CpuAffinityPlan::DisallowedByProcessMask));
        NUDDC_EXPECT_EQ(dCurOutside.fallbackCpu, 3U);

        const CpuAffinityDecision dRemoteMulti = ResolveThreadCpuAffinityDecision(
            2U, 12U, true, 0x18ULL, 64U, false, 4U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dRemoteMulti.plan),
                        static_cast<uint32_t>(CpuAffinityPlan::DisallowedByProcessMask));
        NUDDC_EXPECT_EQ(dRemoteMulti.fallbackCpu, 3U);
    }

    /* 3. CpuSetOnly preserved ONLY for >= maskBits (e.g. >= 64 on x64) or unavailable procMask */
    {
        const CpuAffinityDecision dNoMask = ResolveThreadCpuAffinityDecision(
            1U, 12U, false, 0ULL, 64U, true, 2U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dNoMask.plan),
                        static_cast<uint32_t>(CpuAffinityPlan::CpuSetOnly));
        NUDDC_EXPECT_EQ(dNoMask.fallbackCpu, 1U);

        const CpuAffinityDecision dHigh64 = ResolveThreadCpuAffinityDecision(
            64U, 128U, true, 0x04ULL, 64U, true, 2U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dHigh64.plan),
                        static_cast<uint32_t>(CpuAffinityPlan::CpuSetOnly));
        NUDDC_EXPECT_EQ(dHigh64.fallbackCpu, 64U);

        /* x86 32-bit maskBits: bit 1 disallowed under 0x04, bit 35 uses CpuSetOnly */
        const CpuAffinityDecision dX86Blocked = ResolveThreadCpuAffinityDecision(
            1U, 48U, true, 0x04ULL, 32U, true, 2U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dX86Blocked.plan),
                        static_cast<uint32_t>(CpuAffinityPlan::DisallowedByProcessMask));
        NUDDC_EXPECT_EQ(dX86Blocked.fallbackCpu, 2U);

        const CpuAffinityDecision dX86High = ResolveThreadCpuAffinityDecision(
            35U, 48U, true, 0x04ULL, 32U, true, 2U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dX86High.plan),
                        static_cast<uint32_t>(CpuAffinityPlan::CpuSetOnly));
        NUDDC_EXPECT_EQ(dX86High.fallbackCpu, 35U);
    }

    /* 4. Unpin and OutOfRange + LowestAllowedCpuInMask high-bit edge cases */
    {
        const CpuAffinityDecision dUnpin = ResolveThreadCpuAffinityDecision(
            NUDDC_CPU_UNCHANGED, 12U, true, 0x04ULL, 64U, true, 2U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dUnpin.plan),
                        static_cast<uint32_t>(CpuAffinityPlan::UnpinRestoreProcessMask));

        const CpuAffinityDecision dOor = ResolveThreadCpuAffinityDecision(
            12U, 12U, true, 0x0FFFULL, 64U, true, 2U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dOor.plan),
                        static_cast<uint32_t>(CpuAffinityPlan::OutOfRange));

        NUDDC_EXPECT_EQ(LowestAllowedCpuInMask(0ULL), 0U);
        NUDDC_EXPECT_EQ(LowestAllowedCpuInMask(1ULL << 40), 40U);
    }

    /* 5. Live call sanity: out-of-range CPU must return false without clobbering outAppliedCpu */
    {
        uint32_t applied = 777U;
        const bool okOor = ApplyThreadCpuAffinity(GetCurrentThread(), 255U, applied);
        NUDDC_EXPECT_FALSE(okOor);
        NUDDC_EXPECT_EQ(applied, 777U);
    }
}

NUDDC_TEST(UserSpaceVirtualLockAndPeTextPinHardening) {
    /*
     * Regression: verify PE .text locator, corrupt-header rejection,
     * TryVirtualLockWithWsExpand, and RefcountedCodePin 0->1->2->1->0 symmetry.
     */
    HMODULE hSelf = GetModuleHandleW(nullptr);
    NUDDC_ASSERT_TRUE(hSelf != nullptr);

    /* 1. Real module PE .text lookup succeeds with valid executable span */
    ModuleCodeSpan span{};
    NUDDC_ASSERT_TRUE(FindPeTextSectionFromImage(hSelf, 0U, span));
    NUDDC_EXPECT_TRUE(span.base != nullptr);
    NUDDC_EXPECT_GE(span.bytes, static_cast<size_t>(4096U));

    /* 2. Null / truncated / corrupt PE buffers rejected cleanly without crashing */
    {
        ModuleCodeSpan bad{};
        NUDDC_EXPECT_FALSE(FindPeTextSectionFromImage(nullptr, 0U, bad));

        uint8_t tiny[32]{};
        NUDDC_EXPECT_FALSE(FindPeTextSectionFromImage(tiny, sizeof(tiny), bad));

        uint8_t badDos[256]{};
        badDos[0] = 'X';
        badDos[1] = 'Y';
        NUDDC_EXPECT_FALSE(FindPeTextSectionFromImage(badDos, sizeof(badDos), bad));

        std::vector<uint8_t> badNt(4096U, 0U);
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(badNt.data());
        dos->e_magic  = IMAGE_DOS_SIGNATURE;
        dos->e_lfanew = 128;
        /* Missing NT signature -> must fail cleanly */
        NUDDC_EXPECT_FALSE(FindPeTextSectionFromImage(badNt.data(), badNt.size(), bad));
        NUDDC_EXPECT_TRUE(bad.base == nullptr);
        NUDDC_EXPECT_EQ(bad.bytes, static_cast<size_t>(0U));
    }

    /* 3. TryVirtualLockWithWsExpand null/zero guard + real VirtualAlloc page pin/unpin */
    {
        NUDDC_EXPECT_FALSE(TryVirtualLockWithWsExpand(nullptr, 4096U));
        uint8_t dummy = 0U;
        NUDDC_EXPECT_FALSE(TryVirtualLockWithWsExpand(&dummy, 0U));

        constexpr size_t kAllocBytes = 16U * 1024U;
        void* pageBuf = VirtualAlloc(nullptr, kAllocBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        NUDDC_ASSERT_TRUE(pageBuf != nullptr);
        std::memset(pageBuf, 0xA5, kAllocBytes);
        const bool locked = TryVirtualLockWithWsExpand(pageBuf, kAllocBytes);
        NUDDC_EXPECT_TRUE(locked);
        if (locked) {
            NUDDC_EXPECT_TRUE(VirtualUnlock(pageBuf, kAllocBytes) != FALSE);
        }
        NUDDC_EXPECT_TRUE(VirtualFree(pageBuf, 0U, MEM_RELEASE) != FALSE);
    }

    /* 4. RefcountedCodePin 0 -> 1 -> 2 -> 1 -> 0 symmetry (prevents premature VirtualUnlock) */
    {
        RefcountedCodePin pin;
        NUDDC_EXPECT_EQ(pin.GetRefCount(), 0U);
        NUDDC_EXPECT_FALSE(pin.IsPinned());
        NUDDC_EXPECT_EQ(pin.GetPinnedBytes(), static_cast<size_t>(0U));
        NUDDC_EXPECT_FALSE(pin.AcquireForModule(nullptr));

        NUDDC_ASSERT_TRUE(pin.AcquireForModule(hSelf));
        const size_t pinnedBytes = pin.GetPinnedBytes();
        NUDDC_EXPECT_EQ(pin.GetRefCount(), 1U);
        NUDDC_EXPECT_TRUE(pin.IsPinned());
        NUDDC_EXPECT_GE(pinnedBytes, span.bytes);

        NUDDC_ASSERT_TRUE(pin.AcquireForModule(hSelf));
        NUDDC_EXPECT_EQ(pin.GetRefCount(), 2U);
        NUDDC_EXPECT_TRUE(pin.IsPinned());

        /* First Release: refcount drops 2 -> 1, pages MUST remain pinned */
        pin.Release();
        NUDDC_EXPECT_EQ(pin.GetRefCount(), 1U);
        NUDDC_EXPECT_TRUE(pin.IsPinned());
        NUDDC_EXPECT_EQ(pin.GetPinnedBytes(), pinnedBytes);

        /* Second Release: refcount drops 1 -> 0, pages cleanly unlocked */
        pin.Release();
        NUDDC_EXPECT_EQ(pin.GetRefCount(), 0U);
        NUDDC_EXPECT_FALSE(pin.IsPinned());
        NUDDC_EXPECT_EQ(pin.GetPinnedBytes(), static_cast<size_t>(0U));

        /* Extra defensive Release is a safe no-op */
        pin.Release();
        NUDDC_EXPECT_EQ(pin.GetRefCount(), 0U);
    }
}

namespace {

struct QosProbeFixture {
    std::atomic<uint32_t> callbacks{0U};
    std::atomic<ULONG>    observedMemPriority{0U};
    std::atomic<uint32_t> observedQosRefCount{0U};
};

QosProbeFixture* g_qosProbeFixture = nullptr;

void MockQosProbeBufferSwitch(ASIOInt32 /*doubleBufferIndex*/, ASIOBool /*directProcess*/) {
    QosProbeFixture* fx = g_qosProbeFixture;
    if (fx == nullptr) {
        return;
    }
    ULONG curPrio = 0U;
    if (QueryCurrentProcessMemoryPriority(curPrio)) {
        fx->observedMemPriority.store(curPrio, std::memory_order_release);
    }
    fx->observedQosRefCount.store(GetGlobalPlaybackProcessQos().GetRefCount(), std::memory_order_release);
    fx->callbacks.fetch_add(1U, std::memory_order_release);
}

}  // namespace

NUDDC_TEST(PlaybackScopedProcessQosElevatesAndCleanlyRestoresOnStop) {
    /*
     * Regression: verify MmcssAudioThread elevates ProcessMemoryPriority to
     * MEMORY_PRIORITY_NORMAL (5) + HighQoS while playing and cleanly restores the exact
     * prior ProcessMemoryPriority & resets ProcessPowerThrottling on Stop() (refcount 1 -> 0).
     */
    using FnSetProcInfo = BOOL(WINAPI*)(HANDLE, DWORD, LPVOID, DWORD);
    struct LocalMemPrioInfo { ULONG MemoryPriority; };

    HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
    auto pSetProcInfo = (hKernel32 != nullptr)
        ? reinterpret_cast<FnSetProcInfo>(GetProcAddress(hKernel32, "SetProcessInformation"))
        : nullptr;

    ULONG origMemPrio = 5U;
    const bool hasMemPrioApi = QueryCurrentProcessMemoryPriority(origMemPrio) && (pSetProcInfo != nullptr);

    /* Lower this test process to MEMORY_PRIORITY_BELOW_NORMAL (4) before playback so we can
       prove live kernel elevation to 5 during playback and exact restoration to 4 on Stop(). */
    bool loweredForTest = false;
    if (hasMemPrioApi) {
        LocalMemPrioInfo lowPrio{ 4U };
        if (pSetProcInfo(GetCurrentProcess(), 0U, &lowPrio, static_cast<DWORD>(sizeof(lowPrio))) != FALSE) {
            ULONG checkLow = 0U;
            if (QueryCurrentProcessMemoryPriority(checkLow) && checkLow == 4U) {
                loweredForTest = true;
            }
        }
    }

    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);
    HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    NUDDC_ASSERT_TRUE(hNotify != nullptr);

    int32_t ch0[2][256]{};
    int32_t ch1[2][256]{};
    QosProbeFixture fx{};
    g_qosProbeFixture = &fx;

    MmcssThreadConfig cfg{};
    cfg.shmHeader              = shm.hdr;
    cfg.ringBase               = shm.ring;
    cfg.ringCapacityFrames     = NUDDC_RING_CAPACITY_FRAMES;
    cfg.asioBufferFrames       = 256U;
    cfg.sampleRateHz           = 48000U;
    cfg.initialUrbMs           = 8U;
    cfg.initialQueueCount      = 3U;
    cfg.hNotifyEvent           = hNotify;
    cfg.interleaveFn           = &InterleavePcmS32_Sse2;
    cfg.channelBuffers[0][0]   = ch0[0];
    cfg.channelBuffers[0][1]   = ch0[1];
    cfg.channelBuffers[1][0]   = ch1[0];
    cfg.channelBuffers[1][1]   = ch1[1];
    cfg.callbacks.bufferSwitch = &MockQosProbeBufferSwitch;

    NUDDC_EXPECT_EQ(GetGlobalPlaybackProcessQos().GetRefCount(), 0U);

    MmcssAudioThread worker;
    NUDDC_ASSERT_TRUE(worker.Start(cfg));

    const uint64_t t0 = GetTickCount64();
    while (fx.callbacks.load(std::memory_order_acquire) == 0U &&
           (GetTickCount64() - t0) < 2000ULL) {
        Sleep(1U);
    }
    NUDDC_EXPECT_GE(fx.callbacks.load(std::memory_order_acquire), 1U);
    NUDDC_EXPECT_EQ(fx.observedQosRefCount.load(std::memory_order_acquire), 1U);
    if (loweredForTest) {
        NUDDC_EXPECT_EQ(fx.observedMemPriority.load(std::memory_order_acquire), static_cast<ULONG>(5U));
    }

    /* Stop() joins worker -> ~ScopedPlaybackProcessQos must drop refcount to 0 and restore 4U */
    worker.Stop();
    NUDDC_EXPECT_EQ(GetGlobalPlaybackProcessQos().GetRefCount(), 0U);

    if (loweredForTest) {
        ULONG restoredPrio = 0U;
        NUDDC_EXPECT_TRUE(QueryCurrentProcessMemoryPriority(restoredPrio));
        NUDDC_EXPECT_EQ(restoredPrio, static_cast<ULONG>(4U));

        /* Restore original test process priority cleanly */
        LocalMemPrioInfo origInfo{ origMemPrio };
        (void)pSetProcInfo(GetCurrentProcess(), 0U, &origInfo, static_cast<DWORD>(sizeof(origInfo)));
    }

    /* Also verify Refcount 0 -> 1 -> 2 -> 1 -> 0 nesting directly on PlaybackProcessQosManager */
    {
        PlaybackProcessQosManager mgr;
        NUDDC_EXPECT_EQ(mgr.GetRefCount(), 0U);
        mgr.Acquire();
        NUDDC_EXPECT_EQ(mgr.GetRefCount(), 1U);
        mgr.Acquire();
        NUDDC_EXPECT_EQ(mgr.GetRefCount(), 2U);
        mgr.Release();
        NUDDC_EXPECT_EQ(mgr.GetRefCount(), 1U);
        mgr.Release();
        NUDDC_EXPECT_EQ(mgr.GetRefCount(), 0U);
        mgr.Release();
        NUDDC_EXPECT_EQ(mgr.GetRefCount(), 0U);
    }

    g_qosProbeFixture = nullptr;
    CloseHandle(hNotify);
}

NUDDC_TEST(HardWsMinPrefetchAndPersistentDoubleBufferVaReuse) {
    /*
     * Regression: verify PrefetchVirtualMemory wrapper, HARDWS_MIN_ENABLE
     * working-set expansion (preserving soft max), and PersistentVaBuffer zero-VirtualFree
     * VA reuse across disposeBuffers() -> createBuffers() rate switches.
     */
    NUDDC_EXPECT_FALSE(TryPrefetchVirtualRange(nullptr, 4096U));
    uint8_t dummyByte = 0U;
    NUDDC_EXPECT_FALSE(TryPrefetchVirtualRange(&dummyByte, 0U));

    /* Working-set expansion + HARDWS_MIN floor (0-byte best-effort enforce & 4 KB grow) */
    (void)TryExpandProcessWorkingSet(0U);
    NUDDC_EXPECT_TRUE(TryExpandProcessWorkingSet(4096U));

    /* Verify HARDWS_MAX_ENABLE is NEVER set by TryExpandProcessWorkingSet */
    using FnGetWsEx = BOOL(WINAPI*)(HANDLE, PSIZE_T, PSIZE_T, PDWORD);
    HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
    auto pGetWsEx = (hKernel32 != nullptr)
        ? reinterpret_cast<FnGetWsEx>(GetProcAddress(hKernel32, "GetProcessWorkingSetSizeEx"))
        : nullptr;
    if (pGetWsEx != nullptr) {
        SIZE_T minWs = 0;
        SIZE_T maxWs = 0;
        DWORD  flags = 0U;
        if (pGetWsEx(GetCurrentProcess(), &minWs, &maxWs, &flags) != FALSE) {
            NUDDC_EXPECT_GE(minWs, static_cast<SIZE_T>(4096U));
            NUDDC_EXPECT_GE(maxWs, minWs);
            NUDDC_EXPECT_EQ(flags & 0x00000004UL /* QUOTA_LIMITS_HARDWS_MAX_ENABLE */, 0UL);
        }
    }

    /* PersistentVaBuffer full lifecycle: alloc -> dispose (keep VA, unlock) -> reuse same VA -> grow -> free */
    PersistentVaBuffer buf;
    NUDDC_EXPECT_TRUE(buf.Data() == nullptr);
    NUDDC_EXPECT_EQ(buf.ActiveBytes(), static_cast<size_t>(0U));
    NUDDC_EXPECT_EQ(buf.ReservedBytes(), static_cast<size_t>(0U));
    NUDDC_EXPECT_FALSE(buf.IsLocked());
    NUDDC_EXPECT_FALSE(buf.Acquire(0U));

    /* 1. Initial 1024-frame stereo double buffer + 128B anti-4K-alias skew = 16,512 B (5 pages = 20,480 B) */
    constexpr size_t kSize1024 = 1024U * 4U * 4U + 128U;
    NUDDC_ASSERT_TRUE(buf.Acquire(kSize1024));
    void* const vaInitial = buf.Data();
    NUDDC_ASSERT_TRUE(vaInitial != nullptr);
    NUDDC_EXPECT_EQ(reinterpret_cast<uintptr_t>(vaInitial) & 4095U, static_cast<uintptr_t>(0U));
    NUDDC_EXPECT_EQ(buf.ActiveBytes(), kSize1024);
    NUDDC_EXPECT_EQ(buf.CommittedBytes(), static_cast<size_t>(20480U));
    NUDDC_EXPECT_EQ(buf.ReservedBytes(), PersistentVaBuffer::kDefaultReserveBytes);
    NUDDC_EXPECT_TRUE(buf.IsLocked());
    NUDDC_EXPECT_TRUE(TryPrefetchVirtualRange(vaInitial, kSize1024));

    /* Dirty buffer and verify ZeroActive() clears every byte including non-8B tail cleanly */
    std::memset(vaInitial, 0x5A, kSize1024);
    buf.ZeroActive();
    {
        const auto* bytes = static_cast<const uint8_t*>(vaInitial);
        for (size_t i = 0U; i < kSize1024; ++i) {
            NUDDC_EXPECT_EQ(bytes[i], static_cast<uint8_t>(0U));
        }
    }

    /* 2. Simulate disposeBuffers(): VirtualUnlock released, VA & reserved/committed capacity preserved */
    buf.ReleaseActiveKeepVa();
    NUDDC_EXPECT_FALSE(buf.IsLocked());
    NUDDC_EXPECT_EQ(buf.ActiveBytes(), static_cast<size_t>(0U));
    NUDDC_EXPECT_EQ(buf.Data(), vaInitial);
    NUDDC_EXPECT_EQ(buf.CommittedBytes(), static_cast<size_t>(20480U));
    NUDDC_EXPECT_EQ(buf.ReservedBytes(), PersistentVaBuffer::kDefaultReserveBytes);

    /* 3. Simulate next track at smaller/equal buffer size (512 frames + 128B skew = 8,320 B):
          MUST reuse exact same VA (zero VirtualFree TLB shootdown!) and re-lock cleanly. */
    constexpr size_t kSize512 = 512U * 4U * 4U + 128U;
    std::memset(vaInitial, 0xCC, kSize512);
    NUDDC_ASSERT_TRUE(buf.Acquire(kSize512));
    NUDDC_EXPECT_EQ(buf.Data(), vaInitial);
    NUDDC_EXPECT_EQ(buf.ActiveBytes(), kSize512);
    NUDDC_EXPECT_EQ(buf.CommittedBytes(), static_cast<size_t>(20480U));
    NUDDC_EXPECT_EQ(buf.ReservedBytes(), PersistentVaBuffer::kDefaultReserveBytes);
    NUDDC_EXPECT_TRUE(buf.IsLocked());
    {
        const auto* bytes = static_cast<const uint8_t*>(buf.Data());
        NUDDC_EXPECT_EQ(bytes[0], static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(bytes[kSize512 - 1U], static_cast<uint8_t>(0U));
    }

    /* 4. Simulate odd non-multiple-of-8 size to exercise ZeroBytesNoSimd byte tail */
    constexpr size_t kSizeOdd = 4103U;
    NUDDC_ASSERT_TRUE(buf.Acquire(kSizeOdd));
    NUDDC_EXPECT_EQ(buf.Data(), vaInitial);
    std::memset(buf.Data(), 0xEE, kSizeOdd);
    buf.ZeroActive();
    {
        const auto* bytes = static_cast<const uint8_t*>(buf.Data());
        for (size_t i = 0U; i < kSizeOdd; ++i) {
            NUDDC_EXPECT_EQ(bytes[i], static_cast<uint8_t>(0U));
        }
    }

    /* 5. Simulate growth to 4096-frame stereo double buffer + 128B skew = 65,664 B (17 pages = 69,632 B):
          Fixed 192 KB reservation commits delta pages IN-PLACE at exact same VA! */
    constexpr size_t kSize4096 = 4096U * 4U * 4U + 128U;
    NUDDC_ASSERT_TRUE(buf.Acquire(kSize4096));
    void* const vaGrown = buf.Data();
    NUDDC_ASSERT_TRUE(vaGrown != nullptr);
    NUDDC_EXPECT_EQ(vaGrown, vaInitial);
    NUDDC_EXPECT_EQ(buf.ActiveBytes(), kSize4096);
    NUDDC_EXPECT_EQ(buf.CommittedBytes(), static_cast<size_t>(69632U));
    NUDDC_EXPECT_EQ(buf.ReservedBytes(), PersistentVaBuffer::kDefaultReserveBytes);
    NUDDC_EXPECT_TRUE(buf.IsLocked());

    /* 6. Subsequent shrink back to 1024 frames reuses vaGrown without VirtualFree */
    buf.ReleaseActiveKeepVa();
    NUDDC_EXPECT_FALSE(buf.IsLocked());
    NUDDC_ASSERT_TRUE(buf.Acquire(kSize1024));
    NUDDC_EXPECT_EQ(buf.Data(), vaGrown);
    NUDDC_EXPECT_EQ(buf.CommittedBytes(), static_cast<size_t>(69632U));
    NUDDC_EXPECT_EQ(buf.ReservedBytes(), PersistentVaBuffer::kDefaultReserveBytes);
    NUDDC_EXPECT_TRUE(buf.IsLocked());

    /* 7. Simulate Shutdown(): unlocks AND calls VirtualFree(MEM_RELEASE) */
    buf.ReleaseAndFree();
    NUDDC_EXPECT_TRUE(buf.Data() == nullptr);
    NUDDC_EXPECT_EQ(buf.ActiveBytes(), static_cast<size_t>(0U));
    NUDDC_EXPECT_EQ(buf.CommittedBytes(), static_cast<size_t>(0U));
    NUDDC_EXPECT_EQ(buf.ReservedBytes(), static_cast<size_t>(0U));
    NUDDC_EXPECT_FALSE(buf.IsLocked());
    /* Defensive double-free is a safe no-op */
    buf.ReleaseAndFree();
    NUDDC_EXPECT_TRUE(buf.Data() == nullptr);
}

NUDDC_TEST(NoSimdNtMovntiBitExactTailsUnalignedNullMonoAndSilence) {
    const uint32_t testCounts[] = {
        0U, 1U, 2U, 3U, 4U, 5U, 7U, 8U, 9U, 15U, 16U, 17U, 31U, 63U, 64U, 65U, 257U, 1025U
    };

    std::vector<int32_t> srcL(1040U, 0);
    std::vector<int32_t> srcR(1040U, 0);
    for (uint32_t i = 0; i < 1040U; ++i) {
        srcL[i] = SampleL(i + 500U);
        srcR[i] = SampleR(i + 500U);
    }

    auto* alignedDst = static_cast<int32_t*>(_aligned_malloc((1040U * 2U + 16U) * sizeof(int32_t), 64U));
    NUDDC_ASSERT_TRUE(alignedDst != nullptr);

    /* 1. Stereo bit-exactness across all tails & alignment mod-16 = 0, 4, 8, 12 bytes */
    for (uint32_t count : testCounts) {
        for (uint32_t dstLead = 0U; dstLead < 4U; ++dstLead) {
            const size_t total = static_cast<size_t>(count) * 2U + 16U;
            std::vector<int32_t> ref(total, kCanary);
            for (size_t k = 0; k < total; ++k) {
                alignedDst[k] = kCanary;
            }
            const size_t off = 4U + dstLead; /* mod 16 = 0, 4 (fallback), 8 (8B-aligned), 12 (fallback) */
            InterleavePcmS32_Scalar(ref.data() + off, srcL.data() + dstLead, srcR.data() + dstLead, count);
            NuddcInterleavePcmS32NoSimdNt(alignedDst + off, srcL.data() + dstLead, srcR.data() + dstLead, count);
            NUDDC_EXPECT_EQ(std::memcmp(ref.data(), alignedDst, total * sizeof(int32_t)), 0);
        }
    }

    /* 2. Null / mono channels across aligned + unaligned destinations */
    const uint32_t monoCounts[] = { 1U, 2U, 3U, 5U, 8U, 17U, 65U };
    for (uint32_t count : monoCounts) {
        const size_t total = static_cast<size_t>(count) * 2U + 16U;
        for (uint32_t lead = 0U; lead < 4U; ++lead) {
            const size_t off = 4U + lead;
            for (int mode = 0; mode < 3; ++mode) {
                const int32_t* ch0 = (mode == 0) ? (srcL.data() + 1) : nullptr;
                const int32_t* ch1 = (mode == 1) ? (srcR.data() + 2) : nullptr;
                std::vector<int32_t> ref(total, kCanary);
                for (size_t k = 0; k < total; ++k) {
                    alignedDst[k] = kCanary;
                }
                InterleavePcmS32_Scalar(ref.data() + off, ch0, ch1, count);
                NuddcInterleavePcmS32NoSimdNt(alignedDst + off, ch0, ch1, count);
                NUDDC_EXPECT_EQ(std::memcmp(ref.data(), alignedDst, total * sizeof(int32_t)), 0);
            }
        }
    }
    _aligned_free(alignedDst);

    /* 3. Dispatcher resolution and silence wraparound for NUDDC_SIMD_NOSIMD_NT (4) */
    if (GetMaxSupportedSimdLevel() >= SimdLevel::Sse2) {
        NUDDC_EXPECT_EQ(ResolvePcmS32InterleaverForMode(NUDDC_SIMD_NOSIMD_NT), &NuddcInterleavePcmS32NoSimdNt);
    } else {
        NUDDC_EXPECT_EQ(ResolvePcmS32InterleaverForMode(NUDDC_SIMD_NOSIMD_NT), &NuddcInterleavePcmS32NoSimd);
    }

    constexpr uint32_t kCap = 128U;
    std::vector<int32_t> ringMem(kCap * 2U + 16U, kCanary);
    int32_t* ring = ringMem.data() + 8;
    WriteSilenceToRingForMode(ring, kCap, 123ULL, 13U, NUDDC_SILENCE_WORD_DSD, NUDDC_SIMD_NOSIMD_NT);
    for (uint32_t i = 0; i < 13U; ++i) {
        const uint32_t pos = (123U + i) & (kCap - 1U);
        NUDDC_EXPECT_EQ(ring[pos * 2U], static_cast<int32_t>(NUDDC_SILENCE_WORD_DSD));
        NUDDC_EXPECT_EQ(ring[pos * 2U + 1U], static_cast<int32_t>(NUDDC_SILENCE_WORD_DSD));
    }
    NUDDC_EXPECT_EQ(ring[122U * 2U], kCanary);
    for (size_t g = 0; g < 8U; ++g) {
        NUDDC_EXPECT_EQ(ringMem[g], kCanary);
        NUDDC_EXPECT_EQ(ringMem[8U + kCap * 2U + g], kCanary);
    }
}

NUDDC_TEST(HarmonicSyncBufferSizeMappingAllRatesAndSentinels) {
    const struct {
        uint32_t rateHz;
        uint32_t expAuto;
        uint32_t expHarmonic;
        uint32_t expHarmonicLong;
    } kCases[] = {
        {  44100U, 1024U, 3528U, 7056U },
        {  48000U, 1024U, 3072U, 6144U },
        {  88200U, 2048U, 7056U, 7056U },
        {  96000U, 2048U, 3072U, 6144U },
        { 176400U, 4096U, 7056U, 7056U },
        { 192000U, 4096U, 3072U, 6144U },
        { 352800U, 4096U, 7056U, 7056U },
        { 384000U, 4096U, 3072U, 6144U }
    };

    for (const auto& c : kCases) {
        NUDDC_EXPECT_EQ(ResolvePreferredBufferFramesForRate(NUDDC_PREF_BUF_AUTO, c.rateHz), c.expAuto);
        NUDDC_EXPECT_EQ(ResolvePreferredBufferFramesForRate(NUDDC_PREF_BUF_HARMONIC, c.rateHz), c.expHarmonic);
        NUDDC_EXPECT_EQ(ResolvePreferredBufferFramesForRate(NUDDC_PREF_BUF_HARMONIC_LONG, c.rateHz), c.expHarmonicLong);

        /* All harmonic sizes must be multiples of 8 (new ASIO granularity) and within [64..8192] */
        NUDDC_EXPECT_EQ((c.expHarmonic % NUDDC_ASIO_BUFFER_GRANULARITY), 0U);
        NUDDC_EXPECT_EQ((c.expHarmonicLong % NUDDC_ASIO_BUFFER_GRANULARITY), 0U);
        NUDDC_EXPECT_GE(c.expHarmonic, NUDDC_ASIO_MIN_BUFFER_FRAMES);
        NUDDC_EXPECT_LE(c.expHarmonicLong, NUDDC_ASIO_MAX_BUFFER_FRAMES);

        /* Exact zero-beat rational lock with default URB duration (16ms <=192k, 4ms @ 352.8/384k):
         *   44.1k: 3528=80ms (5x16ms), 7056=160ms (10x16ms)
         *   88.2k: 7056=80ms (5x16ms)
         *  176.4k: 7056=40ms (5x8ms; 2 blocks = exact 80ms = 5x16ms)
         *  352.8k: 7056=20ms (5x4ms)
         *   48k..384k: 3072/6144 = exact integer multiples of 16ms/8ms/4ms URBs. */
        const uint32_t urbMs = (c.rateHz >= 352800U) ? 4U : 16U;
        const uint64_t urbNumerator = static_cast<uint64_t>(c.rateHz) * static_cast<uint64_t>(urbMs);
        NUDDC_EXPECT_EQ((static_cast<uint64_t>(c.expHarmonic) * 2000ULL) % urbNumerator, 0ULL);
        NUDDC_EXPECT_EQ((static_cast<uint64_t>(c.expHarmonicLong) * 2000ULL) % urbNumerator, 0ULL);
        if (c.rateHz != 176400U) {
            NUDDC_EXPECT_EQ((static_cast<uint64_t>(c.expHarmonic) * 1000ULL) % urbNumerator, 0ULL);
            NUDDC_EXPECT_EQ((static_cast<uint64_t>(c.expHarmonicLong) * 1000ULL) % urbNumerator, 0ULL);
        }
    }

    /* Fixed multiples of 8 in [64..8192] are returned verbatim; invalid values fall back to auto */
    for (uint32_t fixed : { 64U, 72U, 128U, 512U, 3072U, 3528U, 6144U, 7056U, 8192U }) {
        NUDDC_EXPECT_EQ(ResolvePreferredBufferFramesForRate(fixed, 44100U), fixed);
        NUDDC_EXPECT_EQ(ResolvePreferredBufferFramesForRate(fixed, 384000U), fixed);
    }
    for (uint32_t bad : { 3U, 63U, 65U, 100U, 3527U, 8193U, 8200U }) {
        NUDDC_EXPECT_EQ(ResolvePreferredBufferFramesForRate(bad, 44100U), 1024U);
        NUDDC_EXPECT_EQ(ResolvePreferredBufferFramesForRate(bad, 96000U), 2048U);
        NUDDC_EXPECT_EQ(ResolvePreferredBufferFramesForRate(bad, 384000U), 4096U);
    }
}

NUDDC_TEST(BatchRefillHysteresisMathSafetyClampAndLiveSwitch) {
    /* 1. Default batch=1 produces bit-identical results to prior API across all rates/buffers */
    const uint32_t rates[]  = { 44100U, 48000U, 96000U, 192000U, 352800U, 384000U };
    const uint32_t blocks[] = { 256U, 1024U, 3072U, 3528U, 4096U, 7056U };
    const uint32_t batches[] = { 1U, 2U, 4U, 8U };

    for (uint32_t r : rates) {
        const uint32_t urbMs = (r >= 352800U) ? 4U : 16U;
        for (uint32_t q : { 2U, 3U, 4U, 6U }) {
            if (r >= 352800U && q > 4U) continue;
            const uint32_t usbFloor = ComputeUsbSafetyFloorFrames(urbMs, r, q);
            for (uint32_t b : blocks) {
                const uint32_t t1Def = ComputeTargetRingFill(b, urbMs, r, NUDDC_RING_CAPACITY_FRAMES, q);
                const uint32_t t1Exp = ComputeTargetRingFill(b, urbMs, r, NUDDC_RING_CAPACITY_FRAMES, q, 1U);
                const uint32_t l1Def = ComputeNotifyLowWaterMark(t1Def, b);
                const uint32_t l1Exp = ComputeNotifyLowWaterMark(t1Exp, b, 1U, usbFloor);
                NUDDC_EXPECT_EQ(t1Def, t1Exp);
                NUDDC_EXPECT_EQ(l1Def, l1Exp);

                uint32_t prevT = t1Exp;
                for (uint32_t bm : batches) {
                    const uint32_t t = ComputeTargetRingFill(b, urbMs, r, NUDDC_RING_CAPACITY_FRAMES, q, bm);
                    const uint32_t l = ComputeNotifyLowWaterMark(t, b, bm, usbFloor);
                    NUDDC_EXPECT_LE(t, NUDDC_RING_CAPACITY_FRAMES / 2U);
                    NUDDC_EXPECT_EQ((t % 8U), 0U);
                    NUDDC_EXPECT_GE(t, prevT);
                    NUDDC_EXPECT_LT(l, t);
                    NUDDC_EXPECT_LE(l, t - b);
                    /* Safety floor invariant: lowWaterMark NEVER drops below usbFloor when ring fits usbFloor + b */
                    if (usbFloor + b <= (NUDDC_RING_CAPACITY_FRAMES / 2U)) {
                        NUDDC_EXPECT_GE(l, usbFloor);
                    }
                    prevT = t;
                }
            }
        }
    }

    /* 2. Concrete 48kHz / 1024 / 16ms / Q3: 1x -> 2x -> 4x -> 8x increases hysteresis cleanly */
    {
        const uint32_t fl = ComputeUsbSafetyFloorFrames(16U, 48000U, 3U); /* 2320 */
        const uint32_t t1 = ComputeTargetRingFill(1024U, 16U, 48000U, 65536U, 3U, 1U);
        const uint32_t t2 = ComputeTargetRingFill(1024U, 16U, 48000U, 65536U, 3U, 2U);
        const uint32_t t4 = ComputeTargetRingFill(1024U, 16U, 48000U, 65536U, 3U, 4U);
        const uint32_t t8 = ComputeTargetRingFill(1024U, 16U, 48000U, 65536U, 3U, 8U);
        const uint32_t l4 = ComputeNotifyLowWaterMark(t4, 1024U, 4U, fl);
        const uint32_t l8 = ComputeNotifyLowWaterMark(t8, 1024U, 8U, fl);
        NUDDC_EXPECT_EQ(t2 - t1, 1024U);
        NUDDC_EXPECT_EQ(t4 - t1, 3U * 1024U);
        NUDDC_EXPECT_EQ(t8 - t1, 7U * 1024U);
        NUDDC_EXPECT_EQ(t4 - l4, 4U * 1024U);
        NUDDC_EXPECT_EQ(t8 - l8, 8U * 1024U);
        NUDDC_EXPECT_GE(l4, fl);
        NUDDC_EXPECT_GE(l8, fl);

        /* High-rate / large-buffer clean power-of-2 snap: 192kHz / 4096 / 16ms / Q6 / req 8x
         * snaps cleanly to effBatch=2x (target = 18448 + 2*4096 = 26640 <= 32768, low = 18448). */
        const uint32_t fl192  = ComputeUsbSafetyFloorFrames(16U, 192000U, 6U);
        const uint32_t eff192 = ComputeEffectiveAsioBatchMultiplier(4096U, 16U, 192000U, 65536U, 6U, 8U);
        const uint32_t t192   = ComputeTargetRingFill(4096U, 16U, 192000U, 65536U, 6U, 8U);
        const uint32_t l192   = ComputeNotifyLowWaterMark(t192, 4096U, 8U, fl192);
        NUDDC_EXPECT_EQ(eff192, 2U);
        NUDDC_EXPECT_EQ(t192, 26640U);
        NUDDC_EXPECT_EQ(l192, fl192);
        NUDDC_EXPECT_EQ(t192 - l192, 2U * 4096U);
    }

    /* 3. Live MmcssAudioThread switch: 1x -> 4x (with NOSIMD_NT) -> 1x updates Producer.NotifyThreshold & refills burst */
    {
        TestShm shm;
        NUDDC_ASSERT_TRUE(shm.raw != nullptr);
        shm.hdr->Meta.SampleRateHz     = 48000U;
        shm.hdr->Meta.AsioBufferFrames = 256U;
        shm.hdr->Consumer.ActiveUrbMs       = 8U;
        shm.hdr->Consumer.ActiveQueueCount  = 3U;
        shm.hdr->Consumer.ActiveTuningGen   = 1U;
        shm.hdr->Consumer.RequestedSimdMode = NUDDC_SHM_PACK_ASIO_MODE(NUDDC_SIMD_SSE2, NUDDC_ASIO_BATCH_1X);

        HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        NUDDC_ASSERT_TRUE(hNotify != nullptr);

        std::vector<int32_t> b0L(256U, 0), b1L(256U, 0), b0R(256U, 0), b1R(256U, 0);
        MmcssAudioThread worker;
        LiveHostFixture fx{};
        fx.thread      = &worker;
        fx.ch0[0]      = b0L.data();
        fx.ch0[1]      = b1L.data();
        fx.ch1[0]      = b0R.data();
        fx.ch1[1]      = b1R.data();
        fx.blockFrames = 256U;
        g_liveFixture  = &fx;

        MmcssThreadConfig cfg{};
        cfg.shmHeader              = shm.hdr;
        cfg.ringBase               = shm.ring;
        cfg.ringCapacityFrames     = NUDDC_RING_CAPACITY_FRAMES;
        cfg.asioBufferFrames       = 256U;
        cfg.sampleRateHz           = 48000U;
        cfg.initialUrbMs           = 8U;
        cfg.initialQueueCount      = 3U;
        cfg.hNotifyEvent           = hNotify;
        cfg.interleaveFn           = &InterleavePcmS32_Sse2;
        cfg.channelBuffers[0][0]   = b0L.data();
        cfg.channelBuffers[0][1]   = b1L.data();
        cfg.channelBuffers[1][0]   = b0R.data();
        cfg.channelBuffers[1][1]   = b1R.data();
        cfg.callbacks.bufferSwitch = &MockBufferSwitch;

        NUDDC_ASSERT_TRUE(worker.Start(cfg));

        const uint32_t fl  = ComputeUsbSafetyFloorFrames(8U, 48000U, 3U);
        const uint32_t t1  = ComputeTargetRingFill(256U, 8U, 48000U, NUDDC_RING_CAPACITY_FRAMES, 3U, 1U);
        const uint32_t t4  = ComputeTargetRingFill(256U, 8U, 48000U, NUDDC_RING_CAPACITY_FRAMES, 3U, 4U);
        const uint32_t l4  = ComputeNotifyLowWaterMark(t4, 256U, 4U, fl);

        /* Wait for initial 1x fill */
        const uint64_t startTick = GetTickCount64();
        while (ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex) + 256ULL <= static_cast<uint64_t>(t1) &&
               (GetTickCount64() - startTick) < 2000ULL) {
            Sleep(1U);
        }
        const uint64_t writeAt1x = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
        NUDDC_EXPECT_GE(writeAt1x, static_cast<uint64_t>(t1 - 256U));

        /* Live switch to 4x batch + 0-SIMD-NT */
        ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode,
                          NUDDC_SHM_PACK_ASIO_MODE(NUDDC_SIMD_NOSIMD_NT, NUDDC_ASIO_BATCH_4X));
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 2U);
        SetEvent(hNotify);

        const uint64_t swTick = GetTickCount64();
        while (ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex) + 256ULL <= static_cast<uint64_t>(t4) &&
               (GetTickCount64() - swTick) < 2000ULL) {
            Sleep(1U);
        }
        const uint64_t writeAt4x = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
        NUDDC_EXPECT_LT(writeAt1x, writeAt4x);
        NUDDC_EXPECT_GE(writeAt4x, static_cast<uint64_t>(t4 - 256U));
        NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold), l4);

        worker.Stop();
        g_liveFixture = nullptr;
        CloseHandle(hNotify);
    }
}

NUDDC_TEST(V18CompactRingLiveBatchPromotionAndPowerOf2Snapping) {
    /*
     * P1-1 + P2-3 + P2-5(b):
     *   1. Verify 176.4 kHz / 7056 / 16ms / Q3 / cap=65536 snaps req 4x/8x cleanly to eff 2x
     *      giving exact [5..5] zero-beat 80 ms span (14112 = 2*7056 = 5*16ms, never odd 3x [7..8]).
     *   2. Verify compact ring headroom starting at Batch=1x allows live 2x/4x/8x promotion
     *      without silent 1x clamp across harmonic sizes (3072/3528/6144/7056) and Auto 1024/2048.
     */
    {
        const uint32_t fl176 = ComputeUsbSafetyFloorFrames(16U, 176400U, 3U); /* 8484 */
        NUDDC_EXPECT_EQ(ComputeEffectiveAsioBatchMultiplier(7056U, 16U, 176400U, 65536U, 3U, 1U), 1U);
        NUDDC_EXPECT_EQ(ComputeEffectiveAsioBatchMultiplier(7056U, 16U, 176400U, 65536U, 3U, 2U), 2U);
        NUDDC_EXPECT_EQ(ComputeEffectiveAsioBatchMultiplier(7056U, 16U, 176400U, 65536U, 3U, 4U), 2U);
        NUDDC_EXPECT_EQ(ComputeEffectiveAsioBatchMultiplier(7056U, 16U, 176400U, 65536U, 3U, 8U), 2U);

        const uint32_t t4 = ComputeTargetRingFill(7056U, 16U, 176400U, 65536U, 3U, 4U);
        const uint32_t l4 = ComputeNotifyLowWaterMark(t4, 7056U, 4U, fl176);
        const uint32_t t8 = ComputeTargetRingFill(7056U, 16U, 176400U, 65536U, 3U, 8U);
        const uint32_t l8 = ComputeNotifyLowWaterMark(t8, 7056U, 8U, fl176);
        NUDDC_EXPECT_EQ(t4, 22600U);
        NUDDC_EXPECT_EQ(l4, 8488U);
        NUDDC_EXPECT_EQ(t4 - l4, 2U * 7056U); /* Exact 14112 frames = 80 ms = 5 x 16 ms URBs */
        NUDDC_EXPECT_GE(l4, fl176);
        NUDDC_EXPECT_EQ(t8, t4);
        NUDDC_EXPECT_EQ(l8, l4);
    }

    /* Compact ring (Batch=1x start): 1024 -> 32768 fits full 8x; harmonic sizes -> 65536 fit live promotion */
    const struct {
        uint32_t rateHz;
        uint32_t bufFrames;
        uint32_t urbMs;
        uint32_t compactCap;
        uint32_t expEff2;
        uint32_t expEff4;
        uint32_t expEff8;
    } kCases[] = {
        {  44100U, 1024U, 16U, 32768U, 2U, 4U, 8U },
        {  48000U, 1024U, 16U, 32768U, 2U, 4U, 8U },
        {  44100U, 3528U, 16U, 65536U, 2U, 4U, 8U },
        {  48000U, 3072U, 16U, 65536U, 2U, 4U, 8U },
        {  44100U, 7056U, 16U, 65536U, 2U, 2U, 2U },
        {  48000U, 6144U, 16U, 65536U, 2U, 4U, 4U },
        {  88200U, 2048U, 16U, 65536U, 2U, 4U, 8U },
        {  96000U, 2048U, 16U, 65536U, 2U, 4U, 8U },
        {  96000U, 3072U, 16U, 65536U, 2U, 4U, 8U },
        { 176400U, 7056U, 16U, 65536U, 2U, 2U, 2U },
        { 192000U, 3072U, 16U, 65536U, 2U, 4U, 4U },
        { 192000U, 6144U, 16U, 65536U, 2U, 2U, 2U },
        { 352800U, 7056U,  4U, 65536U, 2U, 2U, 2U },
        { 384000U, 3072U,  4U, 65536U, 2U, 4U, 8U },
        { 384000U, 6144U,  4U, 65536U, 2U, 4U, 4U }
    };

    for (const auto& c : kCases) {
        const uint32_t fl = ComputeUsbSafetyFloorFrames(c.urbMs, c.rateHz, 3U);
        NUDDC_EXPECT_EQ(ComputeEffectiveAsioBatchMultiplier(c.bufFrames, c.urbMs, c.rateHz, c.compactCap, 3U, 2U), c.expEff2);
        NUDDC_EXPECT_EQ(ComputeEffectiveAsioBatchMultiplier(c.bufFrames, c.urbMs, c.rateHz, c.compactCap, 3U, 4U), c.expEff4);
        NUDDC_EXPECT_EQ(ComputeEffectiveAsioBatchMultiplier(c.bufFrames, c.urbMs, c.rateHz, c.compactCap, 3U, 8U), c.expEff8);

        for (uint32_t req : { 2U, 4U, 8U }) {
            const uint32_t eff = ComputeEffectiveAsioBatchMultiplier(c.bufFrames, c.urbMs, c.rateHz, c.compactCap, 3U, req);
            const uint32_t t   = ComputeTargetRingFill(c.bufFrames, c.urbMs, c.rateHz, c.compactCap, 3U, req);
            const uint32_t l   = ComputeNotifyLowWaterMark(t, c.bufFrames, req, fl);
            NUDDC_EXPECT_GE(eff, 2U); /* Zero silent 1x clamp! */
            NUDDC_EXPECT_LE(t, c.compactCap / 2U);
            NUDDC_EXPECT_EQ(t - l, eff * c.bufFrames);
            NUDDC_EXPECT_GE(l, fl);
        }
    }
}

NUDDC_TEST(V19LiveNoSimdNtAndBatchHarmonicOnMmcssThread) {
    /*
     * Verify 0-SIMD-NT (MOVNTI) + Harmonic 7056 + Batch 4x (snapped -> eff 2x) + live SIMD switch
     * on MmcssAudioThread stays 100% bit-perfect across every block and ring wraparound.
     */
    constexpr uint32_t kBlock = 7056U;
    constexpr uint32_t kRate  = 176400U;
    constexpr uint32_t kUrbMs = 16U;
    constexpr uint32_t kQ     = 3U;

    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);
    shm.hdr->Meta.SampleRateHz       = kRate;
    shm.hdr->Meta.FormatTag          = NUDDC_FMT_PCM_S32LE;
    shm.hdr->Meta.AsioBufferFrames   = kBlock;
    shm.hdr->Meta.RingCapacityFrames = NUDDC_RING_CAPACITY_FRAMES;
    shm.hdr->Meta.RingMask           = NUDDC_RING_MASK;
    shm.hdr->Consumer.StreamState    = NUDDC_STATE_RUNNING;
    shm.hdr->Consumer.ActiveUrbMs    = kUrbMs;
    shm.hdr->Consumer.ActiveQueueCount = kQ;
    shm.hdr->Consumer.ActiveTuningGen  = 1U;
    shm.hdr->Consumer.RequestedSimdMode = NUDDC_SHM_PACK_ASIO_MODE(
        NUDDC_SIMD_NOSIMD_NT, NUDDC_ASIO_BATCH_4X);

    HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    NUDDC_ASSERT_TRUE(hNotify != nullptr);

    std::vector<int32_t> b0L(kBlock, 0), b1L(kBlock, 0), b0R(kBlock, 0), b1R(kBlock, 0);
    for (uint32_t i = 1U; i < kBlock; ++i) {
        const int32_t vL = static_cast<int32_t>(SampleL(i + 100U));
        const int32_t vR = static_cast<int32_t>(SampleR(i + 100U));
        b0L[i] = vL; b1L[i] = vL;
        b0R[i] = vR; b1R[i] = vR;
    }

    MmcssAudioThread worker;
    MmcssThreadConfig cfg{};
    cfg.shmHeader                = shm.hdr;
    cfg.ringBase                 = shm.ring;
    cfg.ringCapacityFrames       = NUDDC_RING_CAPACITY_FRAMES;
    cfg.asioBufferFrames         = kBlock;
    cfg.sampleRateHz             = kRate;
    cfg.initialUrbMs             = kUrbMs;
    cfg.initialQueueCount        = kQ;
    cfg.hNotifyEvent             = hNotify;
    cfg.interleaveFn             = &NuddcInterleavePcmS32NoSimdNt;
    cfg.channelBuffers[0][0]     = b0L.data();
    cfg.channelBuffers[0][1]     = b1L.data();
    cfg.channelBuffers[1][0]     = b0R.data();
    cfg.channelBuffers[1][1]     = b1R.data();
    cfg.callbacks.bufferSwitch   = [](ASIOInt32 /*idx*/, ASIOBool /*direct*/) {};

    NUDDC_ASSERT_TRUE(worker.Start(cfg));

    auto waitForBlocks = [&](uint64_t minWriteIdx) -> bool {
        const uint64_t t0 = GetTickCount64();
        while (ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex) < minWriteIdx &&
               (GetTickCount64() - t0) < 2500ULL) {
            Sleep(1U);
        }
        return ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex) >= minWriteIdx;
    };

    NUDDC_ASSERT_TRUE(waitForBlocks(static_cast<uint64_t>(kBlock) * 3ULL));
    const uint32_t fl176  = ComputeUsbSafetyFloorFrames(kUrbMs, kRate, kQ);
    const uint32_t t176   = ComputeTargetRingFill(kBlock, kUrbMs, kRate, NUDDC_RING_CAPACITY_FRAMES, kQ, 4U);
    const uint32_t expLow = ComputeNotifyLowWaterMark(t176, kBlock, 4U, fl176);
    NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold), expLow);
    NUDDC_EXPECT_EQ(shm.ring[0], 0);
    NUDDC_EXPECT_EQ(shm.ring[2], b0L[1]);
    NUDDC_EXPECT_EQ(shm.ring[3], b0R[1]);

    const uint64_t tWait0 = GetTickCount64();
    while ((ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags) & NUDDC_PROD_FLAG_WAITING) == 0U &&
           (GetTickCount64() - tWait0) < 2000ULL) {
        Sleep(1U);
    }

    /* Live switch 0-SIMD-NT -> 0-SIMD + Batch 2x -> stays 100% bit-perfect */
    const uint64_t w1 = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
    ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode,
                      NUDDC_SHM_PACK_ASIO_MODE(NUDDC_SIMD_NOSIMD, NUDDC_ASIO_BATCH_2X));
    ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 2U);
    ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, w1 - static_cast<uint64_t>(expLow));
    ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, w1 - static_cast<uint64_t>(expLow));
    SetEvent(hNotify);
    NUDDC_ASSERT_TRUE(waitForBlocks(w1 + static_cast<uint64_t>(kBlock)));
    {
        const uint32_t idx0 = static_cast<uint32_t>(w1 & NUDDC_RING_MASK);
        const uint32_t idx1 = static_cast<uint32_t>((w1 + 1ULL) & NUDDC_RING_MASK);
        NUDDC_EXPECT_EQ(shm.ring[idx0 * 2U], 0);
        NUDDC_EXPECT_EQ(shm.ring[idx1 * 2U], b0L[1]);
        NUDDC_EXPECT_EQ(shm.ring[idx1 * 2U + 1U], b0R[1]);
    }

    worker.Stop();
    CloseHandle(hNotify);
}

namespace {

struct MtaStartStopHarness {
    CRITICAL_SECTION      lifecycleLock{};
    MmcssAudioThread      worker;
    std::atomic<bool>     running{false};
    std::atomic<bool>     stoppingWorker{false};
    std::atomic<bool>     doubleBufNeedsZero{false};
    bool                  needsFormatReapply = false;
    bool                  kernelRunning      = false;
    std::atomic<uint32_t> ioctlStopCount{0U};
    std::atomic<uint32_t> formatReapplyCount{0U};
    std::atomic<uint32_t> switchCount{0U};
    std::atomic<bool>     triggerReentrantStop{false};
    std::atomic<bool>     pauseBeforeWorkerTryLock{false};
    bool                  signalPeerLockInStart = false;
    HANDLE                hWorkerClearedRunning = nullptr;
    HANDLE                hPeerAcquiredLock     = nullptr;
    HANDLE                hNotify               = nullptr;
    MmcssThreadConfig     cfg{};

    MtaStartStopHarness() {
        InitializeCriticalSection(&lifecycleLock);
        hWorkerClearedRunning = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        hPeerAcquiredLock     = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        hNotify               = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    ~MtaStartStopHarness() {
        (void)Stop();
        if (hNotify != nullptr) { CloseHandle(hNotify); }
        if (hPeerAcquiredLock != nullptr) { CloseHandle(hPeerAcquiredLock); }
        if (hWorkerClearedRunning != nullptr) { CloseHandle(hWorkerClearedRunning); }
        DeleteCriticalSection(&lifecycleLock);
    }

    /* Mirrors NuddcAsioDriver::stop() recursive CRITICAL_SECTION & re-entrant worker protocol. */
    ASIOError Stop() noexcept {
        if (worker.IsOnWorkerThread()) {
            doubleBufNeedsZero.store(true, std::memory_order_release);
            running.store(false, std::memory_order_release);
            worker.RequestAsyncStop();
            worker.ResetPositionTracking();

            if (pauseBeforeWorkerTryLock.load(std::memory_order_acquire)) {
                if (hWorkerClearedRunning != nullptr) {
                    SetEvent(hWorkerClearedRunning);
                }
                if (hPeerAcquiredLock != nullptr) {
                    (void)WaitForSingleObject(hPeerAcquiredLock, 2000U);
                }
            }

            bool gotLock = false;
            while (!stoppingWorker.load(std::memory_order_acquire)) {
                if (TryEnterCriticalSection(&lifecycleLock) != FALSE) {
                    gotLock = true;
                    break;
                }
                SwitchToThread();
            }
            if (!gotLock) {
                /* Peer thread holding lifecycleLock is joining this worker and will issue IOCTL_NUDDC_STOP. */
                return ASE_OK;
            }
            running.store(false, std::memory_order_release);
            kernelRunning = false;
            ioctlStopCount.fetch_add(1U, std::memory_order_acq_rel);
            needsFormatReapply = true;
            LeaveCriticalSection(&lifecycleLock);
            return ASE_OK;
        }

        EnterCriticalSection(&lifecycleLock);
        if (!running.load(std::memory_order_acquire) &&
            !worker.IsRunning() &&
            !worker.HasThreadHandle()) {
            doubleBufNeedsZero.store(false, std::memory_order_release);
            LeaveCriticalSection(&lifecycleLock);
            return ASE_OK;
        }

        stoppingWorker.store(true, std::memory_order_release);
        worker.Stop();
        running.store(false, std::memory_order_release);
        stoppingWorker.store(false, std::memory_order_release);
        worker.ResetPositionTracking();

        kernelRunning = false;
        ioctlStopCount.fetch_add(1U, std::memory_order_acq_rel);
        doubleBufNeedsZero.store(false, std::memory_order_release);
        needsFormatReapply = true;
        LeaveCriticalSection(&lifecycleLock);
        return ASE_OK;
    }

    /* Mirrors NuddcAsioDriver::start(): delegate HasThreadHandle() to Stop(). */
    ASIOError Start() noexcept {
        if (worker.IsOnWorkerThread()) {
            return ASE_InvalidMode;
        }

        EnterCriticalSection(&lifecycleLock);
        if (signalPeerLockInStart && hPeerAcquiredLock != nullptr) {
            SetEvent(hPeerAcquiredLock);
        }

        if (running.load(std::memory_order_acquire)) {
            if (worker.IsRunning()) {
                LeaveCriticalSection(&lifecycleLock);
                return ASE_OK;
            }
            (void)Stop();
        } else if (worker.HasThreadHandle()) {
            /* Recursive Stop() guarantees IOCTL_NUDDC_STOP + needsFormatReapply=true. */
            (void)Stop();
        }

        /* Invariant: kernel MUST be stopped and thread handle joined before re-priming SHM / restart. */
        if (kernelRunning || worker.HasThreadHandle()) {
            LeaveCriticalSection(&lifecycleLock);
            return ASE_HWMalfunction;
        }

        doubleBufNeedsZero.store(false, std::memory_order_release);
        if (needsFormatReapply) {
            formatReapplyCount.fetch_add(1U, std::memory_order_acq_rel);
            needsFormatReapply = false;
        }

        if (cfg.shmHeader != nullptr) {
            ShmStoreRelease64(&cfg.shmHeader->Producer.WriteFrameIndex, 0ULL);
            ShmStoreRelease64(&cfg.shmHeader->Producer.ProducerBlocksDone, 0ULL);
            ShmStoreRelease32(&cfg.shmHeader->Producer.ProducerFlags, NUDDC_PROD_FLAG_PRIMED);
            ShmStoreRelease64(&cfg.shmHeader->Consumer.ReadFrameIndex, 0ULL);
            ShmStoreRelease64(&cfg.shmHeader->Consumer.SubmittedFrameIndex, 0ULL);
        }

        kernelRunning = true;
        worker.ResetPositionTracking();
        if (!worker.Start(cfg)) {
            kernelRunning = false;
            ioctlStopCount.fetch_add(1U, std::memory_order_acq_rel);
            needsFormatReapply = true;
            LeaveCriticalSection(&lifecycleLock);
            return ASE_HWMalfunction;
        }
        running.store(true, std::memory_order_release);
        LeaveCriticalSection(&lifecycleLock);
        return ASE_OK;
    }
};

MtaStartStopHarness* g_mtaHarness = nullptr;

void MockMtaRaceBufferSwitch(ASIOInt32 /*doubleBufferIndex*/, ASIOBool /*directProcess*/) {
    MtaStartStopHarness* h = g_mtaHarness;
    if (h == nullptr) {
        return;
    }
    h->switchCount.fetch_add(1U, std::memory_order_acq_rel);
    if (h->triggerReentrantStop.exchange(false, std::memory_order_acq_rel)) {
        (void)h->Stop();
    }
}

}  // namespace

NUDDC_TEST(U_P1_3_MtaStartVsReentrantStopLifecycleAndAtomicLatencyCache) {
    /* 1. Regression: verify recursive stop() from start() across BOTH MTA race orderings */
    {
        TestShm shm;
        NUDDC_ASSERT_TRUE(shm.raw != nullptr);
        constexpr uint32_t kBlock = 256U;
        std::vector<int32_t> b0L(kBlock, 0), b1L(kBlock, 0), b0R(kBlock, 0), b1R(kBlock, 0);

        MtaStartStopHarness harness;
        NUDDC_ASSERT_TRUE(harness.hWorkerClearedRunning != nullptr);
        NUDDC_ASSERT_TRUE(harness.hPeerAcquiredLock != nullptr);
        NUDDC_ASSERT_TRUE(harness.hNotify != nullptr);

        harness.cfg.shmHeader              = shm.hdr;
        harness.cfg.ringBase               = shm.ring;
        harness.cfg.ringCapacityFrames     = NUDDC_RING_CAPACITY_FRAMES;
        harness.cfg.asioBufferFrames       = kBlock;
        harness.cfg.sampleRateHz           = 48000U;
        harness.cfg.initialUrbMs           = 4U;
        harness.cfg.initialQueueCount      = 3U;
        harness.cfg.hNotifyEvent           = harness.hNotify;
        harness.cfg.interleaveFn           = &InterleavePcmS32_Sse2;
        harness.cfg.channelBuffers[0][0]   = b0L.data();
        harness.cfg.channelBuffers[0][1]   = b1L.data();
        harness.cfg.channelBuffers[1][0]   = b0R.data();
        harness.cfg.channelBuffers[1][1]   = b1R.data();
        harness.cfg.callbacks.bufferSwitch = &MockMtaRaceBufferSwitch;
        g_mtaHarness = &harness;

        auto wakeWorkerWithEmptyRing = [&]() {
            const uint64_t w = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
            ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, w);
            ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, w);
            SetEvent(harness.hNotify);
        };

        /* Initial clean start */
        harness.signalPeerLockInStart = false;
        harness.pauseBeforeWorkerTryLock.store(false, std::memory_order_release);
        harness.triggerReentrantStop.store(false, std::memory_order_release);
        NUDDC_ASSERT_TRUE(harness.Start() == ASE_OK);

        /* Case A: Peer start() wins lifecycleLock AFTER worker cleared running=false */
        for (uint32_t iter = 0U; iter < 4U; ++iter) {
            ResetEvent(harness.hWorkerClearedRunning);
            ResetEvent(harness.hPeerAcquiredLock);
            harness.pauseBeforeWorkerTryLock.store(true, std::memory_order_release);
            harness.triggerReentrantStop.store(true, std::memory_order_release);

            /* Drain ring so worker is guaranteed to fire bufferSwitch() immediately. */
            const uint64_t tWake0 = GetTickCount64();
            DWORD waitCleared = WAIT_TIMEOUT;
            while (waitCleared != WAIT_OBJECT_0 && (GetTickCount64() - tWake0) < 3000ULL) {
                wakeWorkerWithEmptyRing();
                waitCleared = WaitForSingleObject(harness.hWorkerClearedRunning, 25U);
            }
            NUDDC_ASSERT_TRUE(waitCleared == WAIT_OBJECT_0);

            const uint32_t stopsBefore   = harness.ioctlStopCount.load(std::memory_order_acquire);
            const uint32_t reapplyBefore = harness.formatReapplyCount.load(std::memory_order_acquire);

            /* Peer MTA start() enters while running==false && worker.HasThreadHandle()==true */
            harness.signalPeerLockInStart = true;
            const ASIOError startRc = harness.Start();
            harness.signalPeerLockInStart = false;
            NUDDC_ASSERT_TRUE(startRc == ASE_OK);

            /* Must have issued IOCTL_NUDDC_STOP and re-applied format before restarting */
            NUDDC_EXPECT_GE(harness.ioctlStopCount.load(std::memory_order_acquire), stopsBefore + 1U);
            NUDDC_EXPECT_EQ(harness.formatReapplyCount.load(std::memory_order_acquire), reapplyBefore + 1U);
            NUDDC_EXPECT_TRUE(harness.running.load(std::memory_order_acquire));
            NUDDC_EXPECT_TRUE(harness.worker.IsRunning());
        }

        /* Case B: Worker wins lifecycleLock & exits RunLoop (HasThreadHandle still true), then peer calls start() */
        {
            harness.signalPeerLockInStart = false;
            harness.pauseBeforeWorkerTryLock.store(false, std::memory_order_release);
            harness.triggerReentrantStop.store(true, std::memory_order_release);

            const uint64_t t0 = GetTickCount64();
            while ((harness.worker.IsRunning() || harness.worker.HasActiveWorkerId()) &&
                   (GetTickCount64() - t0) < 3000ULL) {
                wakeWorkerWithEmptyRing();
                Sleep(1U);
            }
            NUDDC_EXPECT_FALSE(harness.running.load(std::memory_order_acquire));
            NUDDC_EXPECT_FALSE(harness.worker.HasActiveWorkerId());
            NUDDC_EXPECT_TRUE(harness.worker.HasThreadHandle());
            NUDDC_EXPECT_FALSE(harness.kernelRunning);
            NUDDC_EXPECT_TRUE(harness.needsFormatReapply);

            const uint32_t stopsBefore   = harness.ioctlStopCount.load(std::memory_order_acquire);
            const uint32_t reapplyBefore = harness.formatReapplyCount.load(std::memory_order_acquire);
            NUDDC_ASSERT_TRUE(harness.Start() == ASE_OK);
            NUDDC_EXPECT_GE(harness.ioctlStopCount.load(std::memory_order_acquire), stopsBefore + 1U);
            NUDDC_EXPECT_EQ(harness.formatReapplyCount.load(std::memory_order_acquire), reapplyBefore + 1U);
            NUDDC_EXPECT_TRUE(harness.running.load(std::memory_order_acquire));
        }

        NUDDC_ASSERT_TRUE(harness.Stop() == ASE_OK);
        NUDDC_EXPECT_FALSE(harness.worker.HasThreadHandle());
        NUDDC_EXPECT_FALSE(harness.kernelRunning);
        g_mtaHarness = nullptr;
    }

    /* 2. Verify lock-free std::atomic<uint32_t> latency cache reads under concurrent updates */
    {
        static_assert(std::atomic<uint32_t>::is_always_lock_free,
                      "std::atomic<uint32_t> latency cache must be lock-free");
        static_assert(alignof(NuddcAsioDriver) == 64U,
                      "NuddcAsioDriver 64B cache-line alignment invariant");

        std::atomic<uint32_t> cachedUrbMs{16U};
        std::atomic<uint32_t> cachedQueueCount{3U};
        std::atomic<uint32_t> cachedBatchMult{1U};
        std::atomic<bool>     stopWriter{false};

        constexpr uint32_t kUrbChoices[]   = { 1U, 2U, 4U, 8U, 16U };
        constexpr uint32_t kQueueChoices[] = { 2U, 3U, 4U, 6U };
        constexpr uint32_t kBatchChoices[] = { 1U, 2U, 4U, 8U };

        std::thread writer([&]() {
            uint32_t step = 0U;
            while (!stopWriter.load(std::memory_order_acquire)) {
                cachedUrbMs.store(kUrbChoices[step % 5U], std::memory_order_relaxed);
                cachedQueueCount.store(kQueueChoices[(step / 5U) % 4U], std::memory_order_relaxed);
                cachedBatchMult.store(kBatchChoices[(step / 20U) % 4U], std::memory_order_relaxed);
                ++step;
            }
        });

        constexpr uint32_t kRateHz    = 48000U;
        constexpr uint32_t kBufFrames = 1024U;
        for (int i = 0; i < 4000; ++i) {
            const uint32_t u = cachedUrbMs.load(std::memory_order_relaxed);
            const uint32_t q = cachedQueueCount.load(std::memory_order_relaxed);
            const uint32_t b = cachedBatchMult.load(std::memory_order_relaxed);

            NUDDC_EXPECT_TRUE(u == 1U || u == 2U || u == 4U || u == 8U || u == 16U);
            NUDDC_EXPECT_GE(q, static_cast<uint32_t>(NUDDC_MIN_QUEUE_COUNT));
            NUDDC_EXPECT_LE(q, static_cast<uint32_t>(NUDDC_MAX_QUEUE_COUNT));
            NUDDC_EXPECT_TRUE(b == 1U || b == 2U || b == 4U || b == 8U);

            const uint32_t effBatch = ComputeEffectiveAsioBatchMultiplier(
                kBufFrames, u, kRateHz, NUDDC_RING_CAPACITY_FRAMES, q, b);
            const uint32_t usbFloor = ComputeUsbSafetyFloorFrames(u, kRateHz, q);
            const uint32_t target   = ComputeTargetRingFill(
                kBufFrames, u, kRateHz, NUDDC_RING_CAPACITY_FRAMES, q, effBatch);
            const uint32_t lowWater = ComputeNotifyLowWaterMark(target, kBufFrames, effBatch, usbFloor);
            const uint32_t usbFrames = static_cast<uint32_t>(
                (static_cast<uint64_t>(u) * static_cast<uint64_t>(q) * static_cast<uint64_t>(kRateHz)) / 1000ULL);
            const uint32_t outLatency =
                ((target > kBufFrames + lowWater) ? target : (kBufFrames + lowWater)) + usbFrames + 8U;

            NUDDC_EXPECT_GE(target, kBufFrames * 2U);
            NUDDC_EXPECT_LE(target, NUDDC_RING_CAPACITY_FRAMES / 2U);
            NUDDC_EXPECT_LT(lowWater, target);
            NUDDC_EXPECT_LT(usbFrames, outLatency);
        }

        stopWriter.store(true, std::memory_order_release);
        writer.join();
    }
}

NUDDC_TEST(PublicV120Fixes_M4QuotaFallback_M5LatenciesChanged_M6RateAndPrefBufReset) {
    /* 1. TryVirtualLockRangeWithQuotaFallback locks within existing quota without
          pre-emptively setting HARDWS_MIN_ENABLE, and safely rejects null/zero inputs. */
    {
        NUDDC_EXPECT_FALSE(TryVirtualLockRangeWithQuotaFallback(nullptr, 4096U, 65536U));
        uint8_t dummy = 0U;
        NUDDC_EXPECT_FALSE(TryVirtualLockRangeWithQuotaFallback(&dummy, 0U, 65536U));

        using FnGetWsEx = BOOL(WINAPI*)(HANDLE, PSIZE_T, PSIZE_T, PDWORD);
        HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
        auto pGetWsEx = (hKernel32 != nullptr)
            ? reinterpret_cast<FnGetWsEx>(GetProcAddress(hKernel32, "GetProcessWorkingSetSizeEx"))
            : nullptr;

        DWORD flagsBefore = 0U;
        SIZE_T minBefore  = 0U;
        SIZE_T maxBefore  = 0U;
        const bool gotBefore = (pGetWsEx != nullptr) &&
            (pGetWsEx(GetCurrentProcess(), &minBefore, &maxBefore, &flagsBefore) != FALSE);

        constexpr size_t kBytes = 8192U;
        void* buf = VirtualAlloc(nullptr, kBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        NUDDC_ASSERT_TRUE(buf != nullptr);
        std::memset(buf, 0x3C, kBytes);

        const bool locked = TryVirtualLockRangeWithQuotaFallback(buf, kBytes, 65536U);
        NUDDC_EXPECT_TRUE(locked);

        if (gotBefore && (flagsBefore & 0x00000001UL /* QUOTA_LIMITS_HARDWS_MIN_ENABLE */) == 0UL) {
            SIZE_T minAfter  = 0U;
            SIZE_T maxAfter  = 0U;
            DWORD flagsAfter = 0U;
            if (pGetWsEx(GetCurrentProcess(), &minAfter, &maxAfter, &flagsAfter) != FALSE &&
                minAfter == minBefore) {
                NUDDC_EXPECT_EQ(flagsAfter & 0x00000001UL, 0UL);
            }
        }

        if (locked) {
            NUDDC_EXPECT_TRUE(VirtualUnlock(buf, kBytes) != FALSE);
        }
        NUDDC_EXPECT_TRUE(VirtualFree(buf, 0U, MEM_RELEASE) != FALSE);
    }

    /* 2. Live URB/Queue/Batch changes emit async kAsioLatenciesChanged off worker thread
          ONLY when notifyLatenciesChanged == true and effective latency actually changed,
          and MmcssAudioThread::RunLoop() performs 0 RT registry/prefBuf work across
          ActiveTuningGen bumps and steady playback (H-1). */
    {
        TestShm shm;
        NUDDC_ASSERT_TRUE(shm.raw != nullptr);
        HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        NUDDC_ASSERT_TRUE(hNotify != nullptr);

        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 4U);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, 3U);
        ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode,
                          NUDDC_SHM_PACK_ASIO_MODE(NUDDC_SIMD_SSE2, NUDDC_ASIO_BATCH_1X));
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 1U);

        int32_t ch0[2][256]{};
        int32_t ch1[2][256]{};
        MmcssAudioThread worker;
        LiveHostFixture fx{};
        fx.thread      = &worker;
        fx.blockFrames = 256U;
        fx.ch0[0]      = ch0[0];
        fx.ch0[1]      = ch0[1];
        fx.ch1[0]      = ch1[0];
        fx.ch1[1]      = ch1[1];
        g_liveFixture  = &fx;

        MmcssThreadConfig cfg{};
        cfg.shmHeader                = shm.hdr;
        cfg.ringBase                 = shm.ring;
        cfg.ringCapacityFrames       = NUDDC_RING_CAPACITY_FRAMES;
        cfg.asioBufferFrames         = 256U;
        cfg.sampleRateHz             = 48000U;
        cfg.initialUrbMs             = 4U;
        cfg.initialQueueCount        = 3U;
        cfg.hNotifyEvent             = hNotify;
        cfg.interleaveFn             = &InterleavePcmS32_Sse2;
        cfg.channelBuffers[0][0]     = ch0[0];
        cfg.channelBuffers[0][1]     = ch0[1];
        cfg.channelBuffers[1][0]     = ch1[0];
        cfg.channelBuffers[1][1]     = ch1[1];
        cfg.callbacks.bufferSwitch   = &MockBufferSwitch;
        cfg.callbacks.asioMessage    = &MockAsioMessage;
        cfg.notifyLatenciesChanged   = true;

        NUDDC_ASSERT_TRUE(worker.Start(cfg));

        /* Wait until initial fill settles and worker enters WAITING */
        const uint64_t tArm = GetTickCount64();
        while ((ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags) & NUDDC_PROD_FLAG_WAITING) == 0U &&
               (GetTickCount64() - tArm) < 2000ULL) {
            Sleep(1U);
        }
        NUDDC_EXPECT_EQ(fx.latenciesChangedReceived.load(std::memory_order_acquire), 0U);

        /* (a) SIMD-only change (SSE2 -> NOSIMD): MUST NOT fire kAsioLatenciesChanged or kAsioResetRequest */
        ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode,
                          NUDDC_SHM_PACK_ASIO_MODE(NUDDC_SIMD_NOSIMD, NUDDC_ASIO_BATCH_1X));
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 2U);
        SetEvent(hNotify);
        Sleep(25U);
        NUDDC_EXPECT_EQ(fx.latenciesChangedReceived.load(std::memory_order_acquire), 0U);
        NUDDC_EXPECT_EQ(fx.resetRequestsReceived.load(std::memory_order_acquire), 0U);

        /* (b) Live URB 4 -> 16 ms & Queue 3 -> 6: MUST fire async kAsioLatenciesChanged off worker thread */
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 16U);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, 6U);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 3U);
        SetEvent(hNotify);
        const uint64_t tLat1 = GetTickCount64();
        while (fx.latenciesChangedReceived.load(std::memory_order_acquire) < 1U &&
               (GetTickCount64() - tLat1) < 2000ULL) {
            Sleep(1U);
        }
        NUDDC_EXPECT_EQ(fx.latenciesChangedReceived.load(std::memory_order_acquire), 1U);
        NUDDC_EXPECT_FALSE(fx.sawOnWorkerThreadInLatenciesChanged.load(std::memory_order_acquire));

        /* (c) Live Batch 1x -> 4x: MUST fire a second async kAsioLatenciesChanged */
        ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode,
                          NUDDC_SHM_PACK_ASIO_MODE(NUDDC_SIMD_NOSIMD, NUDDC_ASIO_BATCH_4X));
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 4U);
        SetEvent(hNotify);
        const uint64_t tLat2 = GetTickCount64();
        while (fx.latenciesChangedReceived.load(std::memory_order_acquire) < 2U &&
               (GetTickCount64() - tLat2) < 2000ULL) {
            Sleep(1U);
        }
        NUDDC_EXPECT_EQ(fx.latenciesChangedReceived.load(std::memory_order_acquire), 2U);
        NUDDC_EXPECT_FALSE(fx.sawOnWorkerThreadInLatenciesChanged.load(std::memory_order_acquire));

        /* (c2) H-1: Steady playback >= 1.5 s with ActiveTuningGen bumps stays 100% free of
                RT registry/prefBuf polling (0 spurious reset/latency notifications). */
        uint32_t gen = 5U;
        const uint64_t tSteady0 = GetTickCount64();
        while ((GetTickCount64() - tSteady0) < 1550ULL) {
            const uint64_t w = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
            ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, w);
            ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, w);
            if ((gen % 2U) == 1U) {
                ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode,
                                  NUDDC_SHM_PACK_ASIO_MODE(NUDDC_SIMD_SSE2_NT, NUDDC_ASIO_BATCH_4X));
            } else {
                ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode,
                                  NUDDC_SHM_PACK_ASIO_MODE(NUDDC_SIMD_NOSIMD, NUDDC_ASIO_BATCH_4X));
            }
            ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, gen++);
            SetEvent(hNotify);
            Sleep(50U);
        }
        NUDDC_EXPECT_EQ(fx.latenciesChangedReceived.load(std::memory_order_acquire), 2U);
        NUDDC_EXPECT_EQ(fx.resetRequestsReceived.load(std::memory_order_acquire), 0U);
        NUDDC_EXPECT_TRUE(ShmLoadAcquire64(&shm.hdr->Producer.ProducerBlocksDone) > 10ULL);
        worker.Stop();

        /* (d) When notifyLatenciesChanged == false, live URB/Queue/Batch changes emit 0 notifications */
        fx.latenciesChangedReceived.store(0U, std::memory_order_release);
        ShmStoreRelease64(&shm.hdr->Producer.WriteFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, 0ULL);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 4U);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, 3U);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, gen++);
        cfg.notifyLatenciesChanged = false;
        NUDDC_ASSERT_TRUE(worker.Start(cfg));
        Sleep(20U);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 16U);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, 6U);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, gen++);
        SetEvent(hNotify);
        Sleep(40U);
        NUDDC_EXPECT_EQ(fx.latenciesChangedReceived.load(std::memory_order_acquire), 0U);

        worker.Stop();
        g_liveFixture = nullptr;
        CloseHandle(hNotify);
    }

    /* 3. Pure rate-adaptive buffer reset & HKCU PreferredBufferFrames change decision matrix */
    {
        NUDDC_EXPECT_TRUE(IsRateAdaptivePreferredBufferRegValue(NUDDC_PREF_BUF_AUTO));
        NUDDC_EXPECT_TRUE(IsRateAdaptivePreferredBufferRegValue(NUDDC_PREF_BUF_HARMONIC));
        NUDDC_EXPECT_TRUE(IsRateAdaptivePreferredBufferRegValue(NUDDC_PREF_BUF_HARMONIC_LONG));
        NUDDC_EXPECT_TRUE(IsRateAdaptivePreferredBufferRegValue(99999U)); /* invalid falls back to auto */
        NUDDC_EXPECT_FALSE(IsRateAdaptivePreferredBufferRegValue(64U));
        NUDDC_EXPECT_FALSE(IsRateAdaptivePreferredBufferRegValue(256U));
        NUDDC_EXPECT_FALSE(IsRateAdaptivePreferredBufferRegValue(1024U));
        NUDDC_EXPECT_FALSE(IsRateAdaptivePreferredBufferRegValue(3528U));
        NUDDC_EXPECT_FALSE(IsRateAdaptivePreferredBufferRegValue(8192U));

        uint32_t rec = 0U;
        /* Auto: 44.1k->48k stays 1024 (no reset); 44.1k->96k changes 1024->2048 (reset);
           96k->192k changes 2048->4096 (reset); host override suppresses spurious reset. */
        NUDDC_EXPECT_FALSE(ShouldRequestResetOnRateChange(NUDDC_PREF_BUF_AUTO, 44100U, 48000U, 1024U, true, rec));
        NUDDC_EXPECT_EQ(rec, 1024U);
        NUDDC_EXPECT_TRUE(ShouldRequestResetOnRateChange(NUDDC_PREF_BUF_AUTO, 44100U, 96000U, 1024U, true, rec));
        NUDDC_EXPECT_EQ(rec, 2048U);
        NUDDC_EXPECT_TRUE(ShouldRequestResetOnRateChange(NUDDC_PREF_BUF_AUTO, 96000U, 192000U, 2048U, true, rec));
        NUDDC_EXPECT_EQ(rec, 4096U);
        NUDDC_EXPECT_FALSE(ShouldRequestResetOnRateChange(NUDDC_PREF_BUF_AUTO, 44100U, 96000U, 256U, false, rec));
        NUDDC_EXPECT_FALSE(ShouldRequestResetOnRateChange(NUDDC_PREF_BUF_AUTO, 96000U, 96000U, 1024U, true, rec));

        /* Harmonic: 44.1k (3528) -> 48k (3072) resets; 44.1k (3528) -> 88.2k (7056) resets;
           88.2k (7056) -> 176.4k (7056) keeps 7056 without unnecessary reset. */
        NUDDC_EXPECT_TRUE(ShouldRequestResetOnRateChange(NUDDC_PREF_BUF_HARMONIC, 44100U, 48000U, 3528U, true, rec));
        NUDDC_EXPECT_EQ(rec, 3072U);
        NUDDC_EXPECT_TRUE(ShouldRequestResetOnRateChange(NUDDC_PREF_BUF_HARMONIC, 44100U, 88200U, 3528U, true, rec));
        NUDDC_EXPECT_EQ(rec, 7056U);
        NUDDC_EXPECT_FALSE(ShouldRequestResetOnRateChange(NUDDC_PREF_BUF_HARMONIC, 88200U, 176400U, 7056U, true, rec));
        NUDDC_EXPECT_EQ(rec, 7056U);

        /* Harmonic-Long: 44.1k (7056) -> 48k (6144) resets; 48k (6144) -> 192k (6144) does not. */
        NUDDC_EXPECT_TRUE(ShouldRequestResetOnRateChange(NUDDC_PREF_BUF_HARMONIC_LONG, 44100U, 48000U, 7056U, true, rec));
        NUDDC_EXPECT_EQ(rec, 6144U);
        NUDDC_EXPECT_FALSE(ShouldRequestResetOnRateChange(NUDDC_PREF_BUF_HARMONIC_LONG, 48000U, 192000U, 6144U, true, rec));

        /* Fixed override never triggers rate-change reset */
        NUDDC_EXPECT_FALSE(ShouldRequestResetOnRateChange(1024U, 44100U, 192000U, 1024U, true, rec));
        NUDDC_EXPECT_FALSE(ShouldRequestResetOnRateChange(8192U, 44100U, 384000U, 8192U, true, rec));

        /* Registry PreferredBufferFrames change detection (zero spam on unchanged or equal size) */
        NUDDC_EXPECT_FALSE(ShouldRequestResetOnPrefBufRegChange(NUDDC_PREF_BUF_AUTO, NUDDC_PREF_BUF_AUTO, 44100U, 1024U, rec));
        NUDDC_EXPECT_FALSE(ShouldRequestResetOnPrefBufRegChange(NUDDC_PREF_BUF_AUTO, 1024U, 44100U, 1024U, rec));
        NUDDC_EXPECT_TRUE(ShouldRequestResetOnPrefBufRegChange(NUDDC_PREF_BUF_AUTO, NUDDC_PREF_BUF_HARMONIC, 44100U, 1024U, rec));
        NUDDC_EXPECT_EQ(rec, 3528U);
        NUDDC_EXPECT_TRUE(ShouldRequestResetOnPrefBufRegChange(NUDDC_PREF_BUF_HARMONIC, 256U, 44100U, 3528U, rec));
        NUDDC_EXPECT_EQ(rec, 256U);
        NUDDC_EXPECT_TRUE(ShouldRequestResetOnPrefBufRegChange(NUDDC_PREF_BUF_AUTO, 8192U, 48000U, 1024U, rec));
        NUDDC_EXPECT_EQ(rec, 8192U);
    }
}

NUDDC_TEST(V121_B6_PersistentVaMonotonicCommitAndObjectCodePin) {
    /* 1. PersistentVaBuffer: fixed 192 KB MEM_RESERVE + monotonic MEM_COMMIT across
          1024 -> 2048 -> 4096 -> 7056 -> 8192 frames stereo (+128B skew) with 0 MEM_RELEASE. */
    {
        PersistentVaBuffer buf;
        const uint32_t frameSteps[] = { 1024U, 2048U, 4096U, 7056U, 8192U };
        void* fixedBase = nullptr;
        size_t prevCommitted = 0U;

        for (uint32_t frames : frameSteps) {
            const size_t reqBytes = static_cast<size_t>(frames) * 4U * 4U + 128U;
            const size_t expCommit = (reqBytes + 4095U) & ~static_cast<size_t>(4095U);

            buf.ReleaseActiveKeepVa();
            NUDDC_ASSERT_TRUE(buf.Acquire(reqBytes));
            if (fixedBase == nullptr) {
                fixedBase = buf.Data();
                NUDDC_ASSERT_TRUE(fixedBase != nullptr);
            } else {
                /* Exact same VA across every upward rate step -> 0 VirtualFree TLB IPIs */
                NUDDC_EXPECT_EQ(buf.Data(), fixedBase);
            }
            NUDDC_EXPECT_EQ(buf.ActiveBytes(), reqBytes);
            NUDDC_EXPECT_EQ(buf.ReservedBytes(), PersistentVaBuffer::kDefaultReserveBytes);
            NUDDC_EXPECT_EQ(buf.CommittedBytes(), expCommit);
            NUDDC_EXPECT_LT(prevCommitted, buf.CommittedBytes());
            prevCommitted = buf.CommittedBytes();

            /* VirtualQuery verification: committed prefix [0..expCommit) is MEM_COMMIT,
               uncommitted tail [expCommit..192KB) is MEM_RESERVE. */
            MEMORY_BASIC_INFORMATION mbiCommit{};
            NUDDC_ASSERT_TRUE(VirtualQuery(fixedBase, &mbiCommit, sizeof(mbiCommit)) == sizeof(mbiCommit));
            NUDDC_EXPECT_EQ(mbiCommit.State, static_cast<DWORD>(MEM_COMMIT));
            NUDDC_EXPECT_EQ(mbiCommit.RegionSize, expCommit);

            const auto* tailPtr = static_cast<const uint8_t*>(fixedBase) + expCommit;
            MEMORY_BASIC_INFORMATION mbiReserve{};
            NUDDC_ASSERT_TRUE(VirtualQuery(tailPtr, &mbiReserve, sizeof(mbiReserve)) == sizeof(mbiReserve));
            NUDDC_EXPECT_EQ(mbiReserve.State, static_cast<DWORD>(MEM_RESERVE));
            NUDDC_EXPECT_EQ(mbiReserve.RegionSize, PersistentVaBuffer::kDefaultReserveBytes - expCommit);

            /* Touch last active byte to confirm newly committed delta pages are RW */
            auto* bytes = static_cast<uint8_t*>(fixedBase);
            NUDDC_EXPECT_EQ(bytes[reqBytes - 1U], static_cast<uint8_t>(0U));
            bytes[reqBytes - 1U] = 0x5AU;
        }

        /* 2. >192 KB fallback allocates exact rounded size cleanly and commits all pages */
        constexpr size_t kOver192Kb = static_cast<size_t>(256U) * 1024U;
        NUDDC_ASSERT_TRUE(buf.Acquire(kOver192Kb));
        void* const bigBase = buf.Data();
        NUDDC_ASSERT_TRUE(bigBase != nullptr);
        NUDDC_EXPECT_EQ(buf.ReservedBytes(), kOver192Kb);
        NUDDC_EXPECT_EQ(buf.CommittedBytes(), kOver192Kb);
        NUDDC_EXPECT_EQ(buf.ActiveBytes(), kOver192Kb);
        {
            MEMORY_BASIC_INFORMATION mbiBig{};
            NUDDC_ASSERT_TRUE(VirtualQuery(bigBase, &mbiBig, sizeof(mbiBig)) == sizeof(mbiBig));
            NUDDC_EXPECT_EQ(mbiBig.State, static_cast<DWORD>(MEM_COMMIT));
            NUDDC_EXPECT_GE(mbiBig.RegionSize, kOver192Kb);
        }

        /* 3. ReleaseAndFree returns VA to MEM_FREE and zeroes all size counters */
        buf.ReleaseAndFree();
        NUDDC_EXPECT_TRUE(buf.Data() == nullptr);
        NUDDC_EXPECT_EQ(buf.ActiveBytes(), static_cast<size_t>(0U));
        NUDDC_EXPECT_EQ(buf.CommittedBytes(), static_cast<size_t>(0U));
        NUDDC_EXPECT_EQ(buf.ReservedBytes(), static_cast<size_t>(0U));
        {
            MEMORY_BASIC_INFORMATION mbiFree{};
            NUDDC_ASSERT_TRUE(VirtualQuery(bigBase, &mbiFree, sizeof(mbiFree)) == sizeof(mbiFree));
            NUDDC_EXPECT_EQ(mbiFree.State, static_cast<DWORD>(MEM_FREE));
        }
    }

    /* 4. PersistentObjectAndCodePin: idempotent across disposeBuffers() -> createBuffers(),
          clean explicit Release() idempotence, and automatic destructor release on abandon. */
    {
        HMODULE hSelf = GetModuleHandleW(nullptr);
        NUDDC_ASSERT_TRUE(hSelf != nullptr);

        void* objPage = AllocAlignedHeap(4096U, 64U);
        NUDDC_ASSERT_TRUE(objPage != nullptr);
        std::memset(objPage, 0x33, 4096U);

        RefcountedCodePin localCodePin;
        NUDDC_EXPECT_EQ(localCodePin.GetRefCount(), 0U);

        {
            PersistentObjectAndCodePin pins(localCodePin);
            NUDDC_EXPECT_FALSE(pins.IsObjectLocked());
            NUDDC_EXPECT_FALSE(pins.IsCodePinned());

            /* Initial createBuffers() acquires both pins */
            pins.Acquire(objPage, 4096U, hSelf);
            NUDDC_EXPECT_TRUE(pins.IsObjectLocked());
            NUDDC_EXPECT_TRUE(pins.IsCodePinned());
            NUDDC_EXPECT_EQ(localCodePin.GetRefCount(), 1U);

            /* Subsequent rate switches (disposeBuffers() kept pins -> createBuffers() re-Acquire):
               strictly idempotent, refCount stays 1 (0 PE re-parse / 0 ref leak). */
            pins.Acquire(objPage, 4096U, hSelf);
            pins.Acquire(objPage, 4096U, hSelf);
            NUDDC_EXPECT_TRUE(pins.IsObjectLocked());
            NUDDC_EXPECT_TRUE(pins.IsCodePinned());
            NUDDC_EXPECT_EQ(localCodePin.GetRefCount(), 1U);

            /* Explicit Shutdown() / disconnect Release() drops both pins cleanly */
            pins.Release();
            NUDDC_EXPECT_FALSE(pins.IsObjectLocked());
            NUDDC_EXPECT_FALSE(pins.IsCodePinned());
            NUDDC_EXPECT_EQ(localCodePin.GetRefCount(), 0U);

            /* Double Release() is strictly idempotent (no underflow / no double unlock) */
            pins.Release();
            NUDDC_EXPECT_EQ(localCodePin.GetRefCount(), 0U);

            /* Re-acquire and exit scope without calling Release() (host destroys without dispose):
               destructor must cleanly release both pins. */
            pins.Acquire(objPage, 4096U, hSelf);
            NUDDC_EXPECT_EQ(localCodePin.GetRefCount(), 1U);
        }

        NUDDC_EXPECT_EQ(localCodePin.GetRefCount(), 0U);
        NUDDC_EXPECT_FALSE(localCodePin.IsPinned());
        FreeAlignedHeap(objPage);
    }
}

NUDDC_TEST(V121_StartupAffinityPinAndGenericAutoPolicy) {
    DWORD_PTR procMask = 0;
    DWORD_PTR sysMask  = 0;
    NUDDC_ASSERT_TRUE(GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) != FALSE);
    NUDDC_ASSERT_TRUE(procMask != 0);

    /* Pick a logical CPU guaranteed present in this process's affinity mask */
    const uint32_t allowedCpu = LowestAllowedCpuInMask(static_cast<uint64_t>(procMask));

    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);
    HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    NUDDC_ASSERT_TRUE(hNotify != nullptr);

    constexpr uint32_t kBlockFrames = 256U;
    std::vector<int32_t> buf0L(kBlockFrames, 0), buf1L(kBlockFrames, 0);
    std::vector<int32_t> buf0R(kBlockFrames, 0), buf1R(kBlockFrames, 0);

    /* Part A: Explicit target CPU is pinned cleanly in InitRunLoopCold() before RunLoop() */
    {
        MmcssAudioThread worker;
        LiveHostFixture fx{};
        fx.thread              = &worker;
        fx.ch0[0]              = buf0L.data();
        fx.ch0[1]              = buf1L.data();
        fx.ch1[0]              = buf0R.data();
        fx.ch1[1]              = buf1R.data();
        fx.blockFrames         = kBlockFrames;
        fx.processAffinityMask = procMask;
        fx.probeThreadAffinity.store(true, std::memory_order_release);
        g_liveFixture = &fx;

        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);
        ShmStoreRelease32(&shm.hdr->Consumer.RequestedAsioCpu, allowedCpu);
        ShmStoreRelease32(&shm.hdr->Producer.ActiveAsioCpuIndex, 0xFFFFFFFFU);

        MmcssThreadConfig cfg{};
        cfg.shmHeader              = shm.hdr;
        cfg.ringBase               = shm.ring;
        cfg.ringCapacityFrames     = NUDDC_RING_CAPACITY_FRAMES;
        cfg.asioBufferFrames       = kBlockFrames;
        cfg.sampleRateHz           = 48000U;
        cfg.initialUrbMs           = 4U;
        cfg.hNotifyEvent           = hNotify;
        cfg.channelBuffers[0][0]   = buf0L.data();
        cfg.channelBuffers[0][1]   = buf1L.data();
        cfg.channelBuffers[1][0]   = buf0R.data();
        cfg.channelBuffers[1][1]   = buf1R.data();
        cfg.callbacks.bufferSwitch = &MockBufferSwitch;
        cfg.interleaveFn           = &InterleavePcmS32_Sse2;

        NUDDC_ASSERT_TRUE(worker.Start(cfg));
        const uint64_t t0 = GetTickCount64();
        while (fx.callbacksFired.load(std::memory_order_acquire) == 0U &&
               (GetTickCount64() - t0) < 2000ULL) {
            Sleep(1U);
        }
        NUDDC_EXPECT_GE(fx.callbacksFired.load(std::memory_order_acquire), 1U);
        NUDDC_EXPECT_EQ(fx.observedThreadAffinityMask.load(std::memory_order_acquire),
                        (1ULL << allowedCpu));
        NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex), allowedCpu);

        worker.Stop();
        g_liveFixture = nullptr;
    }

    /* Part B: Generic Public Edition default (auto / NUDDC_CPU_UNCHANGED) must NOT hardcode a core */
    {
        static_assert(NUDDC_DEFAULT_ASIO_CPU == NUDDC_CPU_UNCHANGED,
                      "Public Edition default ASIO CPU policy must remain auto (NUDDC_CPU_UNCHANGED)");

        MmcssAudioThread worker;
        LiveHostFixture fx{};
        fx.thread              = &worker;
        fx.ch0[0]              = buf0L.data();
        fx.ch0[1]              = buf1L.data();
        fx.ch1[0]              = buf0R.data();
        fx.ch1[1]              = buf1R.data();
        fx.blockFrames         = kBlockFrames;
        fx.processAffinityMask = procMask;
        fx.probeThreadAffinity.store(true, std::memory_order_release);
        g_liveFixture = &fx;

        ShmStoreRelease64(&shm.hdr->Producer.WriteFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, 0ULL);
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);
        ShmStoreRelease32(&shm.hdr->Consumer.RequestedAsioCpu, NUDDC_CPU_UNCHANGED);
        ShmStoreRelease32(&shm.hdr->Producer.ActiveAsioCpuIndex, 0xFFFFFFFFU);

        MmcssThreadConfig cfg{};
        cfg.shmHeader              = shm.hdr;
        cfg.ringBase               = shm.ring;
        cfg.ringCapacityFrames     = NUDDC_RING_CAPACITY_FRAMES;
        cfg.asioBufferFrames       = kBlockFrames;
        cfg.sampleRateHz           = 48000U;
        cfg.initialUrbMs           = 4U;
        cfg.hNotifyEvent           = hNotify;
        cfg.channelBuffers[0][0]   = buf0L.data();
        cfg.channelBuffers[0][1]   = buf1L.data();
        cfg.channelBuffers[1][0]   = buf0R.data();
        cfg.channelBuffers[1][1]   = buf1R.data();
        cfg.callbacks.bufferSwitch = &MockBufferSwitch;
        cfg.interleaveFn           = &InterleavePcmS32_Sse2;

        NUDDC_ASSERT_TRUE(worker.Start(cfg));
        const uint64_t t0 = GetTickCount64();
        while (fx.callbacksFired.load(std::memory_order_acquire) == 0U &&
               (GetTickCount64() - t0) < 2000ULL) {
            Sleep(1U);
        }
        NUDDC_EXPECT_GE(fx.callbacksFired.load(std::memory_order_acquire), 1U);
        NUDDC_EXPECT_EQ(fx.observedThreadAffinityMask.load(std::memory_order_acquire),
                        static_cast<uint64_t>(procMask));
        NUDDC_EXPECT_NE(ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex), 0xFFFFFFFFU);

        worker.Stop();
        g_liveFixture = nullptr;
    }

    /* Part C: Invalid Start() config returns false cleanly without leaking thread handles */
    {
        MmcssAudioThread worker;
        MmcssThreadConfig badCfg{};
        badCfg.shmHeader = shm.hdr;
        badCfg.ringBase  = shm.ring;
        NUDDC_EXPECT_FALSE(worker.Start(badCfg));
        NUDDC_EXPECT_FALSE(worker.IsRunning());
        NUDDC_EXPECT_FALSE(worker.HasThreadHandle());
    }

    CloseHandle(hNotify);
}

namespace {

struct ExternalRunningFlagFixture {
    MmcssAudioThread*     worker = nullptr;
    std::atomic<bool>     ownerRunning{false};
    std::atomic<bool>     sawRunningOnFirstSwitch{false};
    std::atomic<uint32_t> switches{0U};
};

ExternalRunningFlagFixture* g_extRunFixture = nullptr;

void MockExternalRunningFlagSwitch(ASIOInt32 /*doubleBufferIndex*/, ASIOBool /*directProcess*/) {
    ExternalRunningFlagFixture* fx = g_extRunFixture;
    if (fx == nullptr) {
        return;
    }
    if (fx->switches.fetch_add(1U, std::memory_order_acq_rel) == 0U) {
        fx->sawRunningOnFirstSwitch.store(
            fx->ownerRunning.load(std::memory_order_acquire),
            std::memory_order_release);
        /* Simulate re-entrant stop() clearing ownerRunning on the very first callback */
        fx->ownerRunning.store(false, std::memory_order_release);
        if (fx->worker != nullptr) {
            fx->worker->RequestAsyncStop();
        }
    }
}

}  // namespace

NUDDC_TEST(AuditFixes_ExternalRunningFlagStartupRaceAndQpcEdgeCases) {
    /* 1. externalRunningFlag is published BEFORE ResumeThread() so the very first
          bufferSwitch() observes true, and a re-entrant clear to false inside that
          first callback is NEVER clobbered back to true when Start() returns. */
    {
        TestShm shm;
        NUDDC_ASSERT_TRUE(shm.raw != nullptr);
        HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        NUDDC_ASSERT_TRUE(hNotify != nullptr);

        constexpr uint32_t kBlockFrames = 256U;
        std::vector<int32_t> b0L(kBlockFrames, 0), b1L(kBlockFrames, 0);
        std::vector<int32_t> b0R(kBlockFrames, 0), b1R(kBlockFrames, 0);

        MmcssAudioThread worker;
        ExternalRunningFlagFixture fx{};
        fx.worker = &worker;
        g_extRunFixture = &fx;

        MmcssThreadConfig cfg{};
        cfg.shmHeader              = shm.hdr;
        cfg.ringBase               = shm.ring;
        cfg.ringCapacityFrames     = NUDDC_RING_CAPACITY_FRAMES;
        cfg.asioBufferFrames       = kBlockFrames;
        cfg.sampleRateHz           = 48000U;
        cfg.initialUrbMs           = 4U;
        cfg.hNotifyEvent           = hNotify;
        cfg.channelBuffers[0][0]   = b0L.data();
        cfg.channelBuffers[0][1]   = b1L.data();
        cfg.channelBuffers[1][0]   = b0R.data();
        cfg.channelBuffers[1][1]   = b1R.data();
        cfg.callbacks.bufferSwitch = &MockExternalRunningFlagSwitch;
        cfg.interleaveFn           = &InterleavePcmS32_Sse2;
        cfg.externalRunningFlag    = &fx.ownerRunning;

        NUDDC_ASSERT_TRUE(worker.Start(cfg));
        const uint64_t t0 = GetTickCount64();
        while (worker.IsRunning() && (GetTickCount64() - t0) < 2000ULL) {
            Sleep(1U);
        }
        worker.Stop();

        NUDDC_EXPECT_GE(fx.switches.load(std::memory_order_acquire), 1U);
        NUDDC_EXPECT_TRUE(fx.sawRunningOnFirstSwitch.load(std::memory_order_acquire));
        NUDDC_EXPECT_FALSE(fx.ownerRunning.load(std::memory_order_acquire));

        /* Invalid Start() config must leave externalRunningFlag untouched (false) */
        MmcssThreadConfig badCfg{};
        badCfg.externalRunningFlag = &fx.ownerRunning;
        NUDDC_EXPECT_FALSE(worker.Start(badCfg));
        NUDDC_EXPECT_FALSE(fx.ownerRunning.load(std::memory_order_acquire));

        g_extRunFixture = nullptr;
        CloseHandle(hNotify);
    }

    /* 2. ReadInterpolatedPosition: tiny synthetic qpcFreq (< 1000/32) where
          maxExtrapolationTicks rounds to 0 must STILL clamp extraFrames <= 32 ms
          and never overflow, and Stop() must clear cached QPC frequency. */
    {
        TestShm shmLowFreq;
        NUDDC_ASSERT_TRUE(shmLowFreq.raw != nullptr);
        shmLowFreq.hdr->Meta.QpcFrequencyHz = 10ULL; /* maxExtrapolationTicks = (10*32)/1000 == 0 */
        ShmStoreRelease32(&shmLowFreq.hdr->Consumer.ActiveUrbMs, 4U);
        ShmStoreRelease64(&shmLowFreq.hdr->Consumer.PresentedFrames, 5000ULL);
        ShmStoreRelease64(&shmLowFreq.hdr->Consumer.LastDpcQpcTicks, 1ULL);
        ShmStoreRelease32(&shmLowFreq.hdr->Consumer.TimingSeq, 2U);

        MmcssAudioThread tracker;
        const TimingSnapshot snapLow = tracker.ReadInterpolatedPosition(shmLowFreq.hdr, 48000U);
        const uint64_t maxExtra48k = (32ULL * 48000ULL) / 1000ULL;
        NUDDC_EXPECT_GE(snapLow.samplePosition, 5000ULL);
        NUDDC_EXPECT_LE(snapLow.samplePosition, 5000ULL + maxExtra48k);

        /* Verify Stop() clears m_cachedQpcFreqHz so a subsequent shm with different freq is respected */
        TestShm shmNormal;
        NUDDC_ASSERT_TRUE(shmNormal.raw != nullptr);
        shmNormal.hdr->Meta.QpcFrequencyHz = 10000000ULL;
        HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        NUDDC_ASSERT_TRUE(hNotify != nullptr);
        int32_t b0L[64]{}, b1L[64]{}, b0R[64]{}, b1R[64]{};
        MmcssThreadConfig cfg{};
        cfg.shmHeader              = shmNormal.hdr;
        cfg.ringBase               = shmNormal.ring;
        cfg.ringCapacityFrames     = NUDDC_RING_CAPACITY_FRAMES;
        cfg.asioBufferFrames       = 64U;
        cfg.sampleRateHz           = 48000U;
        cfg.initialUrbMs           = 4U;
        cfg.hNotifyEvent           = hNotify;
        cfg.channelBuffers[0][0]   = b0L;
        cfg.channelBuffers[0][1]   = b1L;
        cfg.channelBuffers[1][0]   = b0R;
        cfg.channelBuffers[1][1]   = b1R;
        cfg.callbacks.bufferSwitch = [](ASIOInt32, ASIOBool) {};
        cfg.interleaveFn           = &InterleavePcmS32_Sse2;

        NUDDC_ASSERT_TRUE(tracker.Start(cfg));
        tracker.Stop();
        tracker.ResetPositionTracking();

        const TimingSnapshot snapAfterStop = tracker.ReadInterpolatedPosition(shmLowFreq.hdr, 48000U);
        NUDDC_EXPECT_GE(snapAfterStop.samplePosition, 5000ULL);
        NUDDC_EXPECT_LE(snapAfterStop.samplePosition, 5000ULL + maxExtra48k);
        CloseHandle(hNotify);
    }

    /* 3. Pure scalar null/null path writes exact zeros and preserves guard canaries */
    {
        std::vector<int32_t> dst(13U * 2U + 8U, kCanary);
        InterleavePcmS32_Scalar(dst.data() + 4, nullptr, nullptr, 13U);
        for (size_t i = 0U; i < 4U; ++i) {
            NUDDC_EXPECT_EQ(dst[i], kCanary);
            NUDDC_EXPECT_EQ(dst[4U + 26U + i], kCanary);
        }
        for (size_t i = 0U; i < 26U; ++i) {
            NUDDC_EXPECT_EQ(dst[4U + i], 0);
        }
    }
}

NUDDC_TEST(V122_LocklessDekkerWaitTimeoutSyncColdAndCacheLineIsolation) {
    /* 1. ShmDekkerSetFlagLockless32 sets target bit, preserves existing bits, and returns prior flags */
    {
        alignas(64) volatile uint32_t flags = NUDDC_PROD_FLAG_PRIMED;
        const uint32_t prev = ShmDekkerSetFlagLockless32(&flags, NUDDC_PROD_FLAG_WAITING);
        NUDDC_EXPECT_EQ(prev, static_cast<uint32_t>(NUDDC_PROD_FLAG_PRIMED));
        NUDDC_EXPECT_EQ(ShmLoadAcquire32(&flags),
                        static_cast<uint32_t>(NUDDC_PROD_FLAG_PRIMED | NUDDC_PROD_FLAG_WAITING));

        const uint32_t prev2 = ShmDekkerSetFlagLockless32(&flags, NUDDC_PROD_FLAG_WAITING);
        NUDDC_EXPECT_EQ(prev2, static_cast<uint32_t>(NUDDC_PROD_FLAG_PRIMED | NUDDC_PROD_FLAG_WAITING));
        ShmStoreRelease32(&flags, prev & ~NUDDC_PROD_FLAG_WAITING);
        NUDDC_EXPECT_EQ(ShmLoadAcquire32(&flags), static_cast<uint32_t>(NUDDC_PROD_FLAG_PRIMED));
    }

    /* 2. CalcAsioWaitTimeoutMs floor (250 ms), scaling, zero-batch clamp, and 60 s cap */
    {
        NUDDC_EXPECT_EQ(CalcAsioWaitTimeoutMs(0U, 0U), static_cast<DWORD>(250U));
        NUDDC_EXPECT_EQ(CalcAsioWaitTimeoutMs(20U, 1U), static_cast<DWORD>(250U));
        NUDDC_EXPECT_EQ(CalcAsioWaitTimeoutMs(20U, 2U), static_cast<DWORD>(250U));
        NUDDC_EXPECT_EQ(CalcAsioWaitTimeoutMs(100U, 1U), static_cast<DWORD>(400U));
        NUDDC_EXPECT_EQ(CalcAsioWaitTimeoutMs(100U, 2U), static_cast<DWORD>(400U));
        NUDDC_EXPECT_EQ(CalcAsioWaitTimeoutMs(100U, 4U), static_cast<DWORD>(800U));
        NUDDC_EXPECT_EQ(CalcAsioWaitTimeoutMs(100U, 8U), static_cast<DWORD>(1600U));
        NUDDC_EXPECT_EQ(CalcAsioWaitTimeoutMs(20000U, 8U), static_cast<DWORD>(60000U));
        NUDDC_EXPECT_EQ(CalcAsioWaitTimeoutMs(100U, 0x80000000U), static_cast<DWORD>(60000U));
        NUDDC_EXPECT_EQ(CalcAsioWaitTimeoutMs(0xFFFFFFFFU, 0xFFFFFFFFU), static_cast<DWORD>(60000U));
        NUDDC_EXPECT_EQ(CalcAsioWaitTimeoutMs(0U, 0xFFFFFFFFU), static_cast<DWORD>(250U));
    }

    /* 3. Verify 64B cache-line isolation of m_liveTuning & m_asioTime vs hot commit & UI position lines */
    {
        constexpr auto off = MmcssAudioThread::GetCacheLineOffsets();
        NUDDC_EXPECT_EQ((off.inBufferSwitch % 64U), static_cast<size_t>(0U));
        NUDDC_EXPECT_EQ((off.liveTuning % 64U), static_cast<size_t>(0U));
        NUDDC_EXPECT_NE((off.inBufferSwitch / 64U), (off.liveTuning / 64U));
        NUDDC_EXPECT_NE((off.blocksDone / 64U), (off.liveTuning / 64U));
        NUDDC_EXPECT_NE((off.liveTuning / 64U), (off.lastReportedSamplePos / 64U));
        NUDDC_EXPECT_NE((off.asioTime / 64U), (off.lastReportedSamplePos / 64U));
    }

    /* 4. Live SyncLiveTuningCold verification: SIMD/Batch/URB updates & latency notification fire cleanly */
    {
        TestShm shm;
        NUDDC_ASSERT_TRUE(shm.raw != nullptr);
        HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        NUDDC_ASSERT_TRUE(hNotify != nullptr);

        ShmStoreRelease32(&shm.hdr->Producer.ProducerFlags, NUDDC_PROD_FLAG_PRIMED);
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 8U);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, 3U);
        ShmStoreRelease32(&shm.hdr->Consumer.RequestedAsioCpu, NUDDC_CPU_UNCHANGED);
        ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode,
                          NUDDC_SHM_PACK_ASIO_MODE(NUDDC_SIMD_SSE2_NT, 0U));
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 1U);

        int32_t ch0[2][256]{};
        int32_t ch1[2][256]{};
        MmcssAudioThread worker;
        LiveHostFixture fx{};
        fx.thread      = &worker;
        fx.blockFrames = 256U;
        fx.ch0[0]      = ch0[0];
        fx.ch0[1]      = ch0[1];
        fx.ch1[0]      = ch1[0];
        fx.ch1[1]      = ch1[1];
        g_liveFixture  = &fx;

        MmcssThreadConfig cfg{};
        cfg.shmHeader              = shm.hdr;
        cfg.ringBase               = shm.ring;
        cfg.ringCapacityFrames     = NUDDC_RING_CAPACITY_FRAMES;
        cfg.asioBufferFrames       = 256U;
        cfg.sampleRateHz           = 48000U;
        cfg.initialUrbMs           = 8U;
        cfg.initialQueueCount      = 3U;
        cfg.hNotifyEvent           = hNotify;
        cfg.interleaveFn           = ResolvePcmS32InterleaverForMode(NUDDC_SIMD_SSE2_NT);
        cfg.notifyLatenciesChanged = true;
        cfg.channelBuffers[0][0]   = ch0[0];
        cfg.channelBuffers[0][1]   = ch0[1];
        cfg.channelBuffers[1][0]   = ch1[0];
        cfg.channelBuffers[1][1]   = ch1[1];
        cfg.callbacks.bufferSwitch = &MockBufferSwitch;
        cfg.onLatenciesChanged     = [](void* ctx, MmcssThreadConfig::AsioMessageFn) noexcept {
            auto* f = static_cast<LiveHostFixture*>(ctx);
            if (f != nullptr) {
                f->latenciesChangedReceived.fetch_add(1U, std::memory_order_release);
            }
        };
        cfg.latenciesChangedCtx    = &fx;

        NUDDC_ASSERT_TRUE(worker.Start(cfg));

        const uint64_t tArm = GetTickCount64();
        while ((ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags) & NUDDC_PROD_FLAG_WAITING) == 0U &&
               (GetTickCount64() - tArm) < 2000ULL) {
            Sleep(1U);
        }
        NUDDC_EXPECT_NE((ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags) & NUDDC_PROD_FLAG_WAITING), 0U);
        NUDDC_EXPECT_NE((ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags) & NUDDC_PROD_FLAG_PRIMED), 0U);

        /* Trigger SyncLiveTuningCold via ActiveTuningGen bump: 16ms / Q4 / NOSIMD_NT / Batch 2x */
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, 16U);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, 4U);
        ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode,
                          NUDDC_SHM_PACK_ASIO_MODE(NUDDC_SIMD_NOSIMD_NT, 1U));
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 2U);
        SetEvent(hNotify);

        const uint32_t expectedEffBatch = ComputeEffectiveAsioBatchMultiplier(
            256U, 16U, 48000U, NUDDC_RING_CAPACITY_FRAMES, 4U, 2U);
        const uint32_t expectedFloor = ComputeUsbSafetyFloorFrames(16U, 48000U, 4U);
        const uint32_t expectedTarget = ComputeTargetRingFill(
            256U, 16U, 48000U, NUDDC_RING_CAPACITY_FRAMES, 4U, expectedEffBatch);
        const uint32_t expectedLow = ComputeNotifyLowWaterMark(
            expectedTarget, 256U, expectedEffBatch, expectedFloor);

        const uint64_t tSync = GetTickCount64();
        while ((ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold) != expectedLow ||
                fx.latenciesChangedReceived.load(std::memory_order_acquire) == 0U) &&
               (GetTickCount64() - tSync) < 2000ULL) {
            Sleep(1U);
        }
        NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold), expectedLow);
        NUDDC_EXPECT_GE(fx.latenciesChangedReceived.load(std::memory_order_acquire), 1U);

        worker.Stop();
        g_liveFixture = nullptr;
        CloseHandle(hNotify);
    }
}

NUDDC_TEST(V123_ScalarInterleavePureIntegerAndAtomicCaches) {
    /* 1. Atomic QPC frequency & SIMD level caches (0 MSVC _Init_thread_* guards) must be
     *    stable and positive across repeated calls. */
    const uint64_t qpc1 = GetCachedQpcFrequencyHz();
    const uint64_t qpc2 = GetCachedQpcFrequencyHz();
    NUDDC_EXPECT_GE(qpc1, 1ULL);
    NUDDC_EXPECT_EQ(qpc1, qpc2);

    const SimdLevel lvl1 = GetMaxSupportedSimdLevel();
    const SimdLevel lvl2 = GetMaxSupportedSimdLevel();
    NUDDC_EXPECT_EQ(static_cast<int>(lvl1), static_cast<int>(lvl2));

    /* 2. InterleavePcmS32_Scalar must be bit-exact across stereo, mono-L, mono-R, and
     *    both-null silence (dispatched to pure-integer FillSilenceContiguousNoSimd)
     *    with odd/prime frame counts and sentinel guards. */
    constexpr uint32_t kCounts[] = { 0U, 1U, 3U, 7U, 16U, 37U, 131U };
    constexpr int32_t  kGuard    = static_cast<int32_t>(0x5A3C9617U);

    for (uint32_t frames : kCounts) {
        std::vector<int32_t> ch0(frames + 4U);
        std::vector<int32_t> ch1(frames + 4U);
        for (uint32_t i = 0U; i < frames + 4U; ++i) {
            ch0[i] = static_cast<int32_t>((i * 2654435761U) ^ 0x13579BDFU);
            ch1[i] = static_cast<int32_t>((i * 2246822519U) ^ 0x2468ACE0U);
        }

        const size_t outWords = static_cast<size_t>(frames) * 2U + 4U;
        std::vector<int32_t> dst(outWords, kGuard);

        /* Stereo */
        InterleavePcmS32_Scalar(dst.data() + 2, ch0.data() + 1, ch1.data() + 1, frames);
        NUDDC_EXPECT_EQ(dst[0], kGuard);
        NUDDC_EXPECT_EQ(dst[1], kGuard);
        NUDDC_EXPECT_EQ(dst[2U + static_cast<size_t>(frames) * 2U], kGuard);
        NUDDC_EXPECT_EQ(dst[3U + static_cast<size_t>(frames) * 2U], kGuard);
        for (uint32_t i = 0U; i < frames; ++i) {
            NUDDC_EXPECT_EQ(dst[2U + i * 2U], ch0[1U + i]);
            NUDDC_EXPECT_EQ(dst[2U + i * 2U + 1U], ch1[1U + i]);
        }

        /* Mono-L */
        std::fill(dst.begin(), dst.end(), kGuard);
        InterleavePcmS32_Scalar(dst.data() + 2, ch0.data() + 1, nullptr, frames);
        NUDDC_EXPECT_EQ(dst[1], kGuard);
        NUDDC_EXPECT_EQ(dst[2U + static_cast<size_t>(frames) * 2U], kGuard);
        for (uint32_t i = 0U; i < frames; ++i) {
            NUDDC_EXPECT_EQ(dst[2U + i * 2U], ch0[1U + i]);
            NUDDC_EXPECT_EQ(dst[2U + i * 2U + 1U], 0);
        }

        /* Mono-R */
        std::fill(dst.begin(), dst.end(), kGuard);
        InterleavePcmS32_Scalar(dst.data() + 2, nullptr, ch1.data() + 1, frames);
        NUDDC_EXPECT_EQ(dst[1], kGuard);
        NUDDC_EXPECT_EQ(dst[2U + static_cast<size_t>(frames) * 2U], kGuard);
        for (uint32_t i = 0U; i < frames; ++i) {
            NUDDC_EXPECT_EQ(dst[2U + i * 2U], 0);
            NUDDC_EXPECT_EQ(dst[2U + i * 2U + 1U], ch1[1U + i]);
        }

        /* Both-null silence */
        std::fill(dst.begin(), dst.end(), kGuard);
        InterleavePcmS32_Scalar(dst.data() + 2, nullptr, nullptr, frames);
        NUDDC_EXPECT_EQ(dst[1], kGuard);
        NUDDC_EXPECT_EQ(dst[2U + static_cast<size_t>(frames) * 2U], kGuard);
        for (uint32_t i = 0U; i < frames; ++i) {
            NUDDC_EXPECT_EQ(dst[2U + i * 2U], 0);
            NUDDC_EXPECT_EQ(dst[2U + i * 2U + 1U], 0);
        }
    }
}

NUDDC_TEST(V123_S1_CfgMgr32MultiSzDeviceInterfaceSelection) {
    /* Verify strict 2 MiB (1,048,576 UTF-16 code units) Multi-SZ allocation cap constant */
    static_assert(kCmMaxListChars == 1048576UL, "kCmMaxListChars must be 1048576 (2 MiB)");
    NUDDC_EXPECT_EQ(kCmMaxListChars, 1048576UL);

    wchar_t out[64];

    /* 1. Single valid entry with standard Multi-SZ double-NUL terminator */
    {
        const wchar_t list[] = L"\\\\?\\usb#vid_20b1&pid_3066#0001\0";
        out[0] = L'X';
        NUDDC_EXPECT_TRUE(SelectFirstDeviceInterfaceFromMultiSz(
            list, _countof(list), out, _countof(out)));
        NUDDC_EXPECT_EQ(std::wcscmp(out, L"\\\\?\\usb#vid_20b1&pid_3066#0001"), 0);
    }

    /* 2. Single valid entry with single NUL terminator (multiSzChars == len + 1) */
    {
        const wchar_t list[] = L"\\\\?\\usb#single";
        out[0] = L'X';
        NUDDC_EXPECT_TRUE(SelectFirstDeviceInterfaceFromMultiSz(
            list, _countof(list), out, _countof(out)));
        NUDDC_EXPECT_EQ(std::wcscmp(out, L"\\\\?\\usb#single"), 0);
    }

    /* 3. Multi-entry list selects exact first entry cleanly */
    {
        const wchar_t list[] = L"\\\\?\\usb#first\0\\\\?\\usb#second\0\\\\?\\usb#third\0";
        out[0] = L'X';
        NUDDC_EXPECT_TRUE(SelectFirstDeviceInterfaceFromMultiSz(
            list, _countof(list), out, _countof(out)));
        NUDDC_EXPECT_EQ(std::wcscmp(out, L"\\\\?\\usb#first"), 0);
    }

    /* 4. Empty lists and null/invalid output buffer guards */
    {
        const wchar_t empty1[] = L"";
        const wchar_t empty2[] = L"\0";
        out[0] = L'X';
        NUDDC_EXPECT_FALSE(SelectFirstDeviceInterfaceFromMultiSz(nullptr, 10U, out, _countof(out)));
        NUDDC_EXPECT_EQ(out[0], L'\0');

        out[0] = L'X';
        NUDDC_EXPECT_FALSE(SelectFirstDeviceInterfaceFromMultiSz(empty1, 0U, out, _countof(out)));
        NUDDC_EXPECT_EQ(out[0], L'\0');

        out[0] = L'X';
        NUDDC_EXPECT_FALSE(SelectFirstDeviceInterfaceFromMultiSz(empty1, _countof(empty1), out, _countof(out)));
        NUDDC_EXPECT_EQ(out[0], L'\0');

        out[0] = L'X';
        NUDDC_EXPECT_FALSE(SelectFirstDeviceInterfaceFromMultiSz(empty2, _countof(empty2), out, _countof(out)));
        NUDDC_EXPECT_EQ(out[0], L'\0');

        const wchar_t valid[] = L"abc\0";
        NUDDC_EXPECT_FALSE(SelectFirstDeviceInterfaceFromMultiSz(valid, _countof(valid), nullptr, 16U));
        out[0] = L'X';
        NUDDC_EXPECT_FALSE(SelectFirstDeviceInterfaceFromMultiSz(valid, _countof(valid), out, 0U));
        out[0] = L'X';
        NUDDC_EXPECT_FALSE(SelectFirstDeviceInterfaceFromMultiSz(valid, _countof(valid), out, 1U));
        NUDDC_EXPECT_EQ(out[0], L'\0');
    }

    /* 5. Malformed unterminated buffer (no NUL within multiSzChars) must be rejected safely */
    {
        const wchar_t unterminated[5] = { L'\\', L'\\', L'?', L'\\', L'u' };
        out[0] = L'X';
        NUDDC_EXPECT_FALSE(SelectFirstDeviceInterfaceFromMultiSz(
            unterminated, _countof(unterminated), out, _countof(out)));
        NUDDC_EXPECT_EQ(out[0], L'\0');
    }

    /* 6. Exact-fit vs overlong entry handling (including multi-entry skip and unterminated tail) */
    {
        wchar_t tiny[6]; /* fits max 5 chars + NUL */
        const wchar_t exactFit[] = L"12345\0";
        tiny[0] = L'X';
        NUDDC_EXPECT_TRUE(SelectFirstDeviceInterfaceFromMultiSz(
            exactFit, _countof(exactFit), tiny, _countof(tiny)));
        NUDDC_EXPECT_EQ(std::wcscmp(tiny, L"12345"), 0);

        const wchar_t tooLong[] = L"123456\0";
        tiny[0] = L'X';
        NUDDC_EXPECT_FALSE(SelectFirstDeviceInterfaceFromMultiSz(
            tooLong, _countof(tooLong), tiny, _countof(tiny)));
        NUDDC_EXPECT_EQ(tiny[0], L'\0');

        const wchar_t skipLongThenValid[] = L"123456789\0ok123\0";
        tiny[0] = L'X';
        NUDDC_EXPECT_TRUE(SelectFirstDeviceInterfaceFromMultiSz(
            skipLongThenValid, _countof(skipLongThenValid), tiny, _countof(tiny)));
        NUDDC_EXPECT_EQ(std::wcscmp(tiny, L"ok123"), 0);

        /* Overlong entry followed by unterminated second entry -> rejected */
        const wchar_t longThenUnterm[] = { L'1', L'2', L'3', L'4', L'5', L'6', L'\0', L'a', L'b' };
        tiny[0] = L'X';
        NUDDC_EXPECT_FALSE(SelectFirstDeviceInterfaceFromMultiSz(
            longThenUnterm, _countof(longThenUnterm), tiny, _countof(tiny)));
        NUDDC_EXPECT_EQ(tiny[0], L'\0');
    }

    /* 7. Strict cap enforcement: kCmMaxListChars accepted, kCmMaxListChars + 1 rejected */
    {
        const wchar_t valid[] = L"\\\\?\\usb#captest\0";
        out[0] = L'X';
        NUDDC_EXPECT_FALSE(SelectFirstDeviceInterfaceFromMultiSz(
            valid, static_cast<size_t>(kCmMaxListChars) + 1U, out, _countof(out)));
        NUDDC_EXPECT_EQ(out[0], L'\0');

        std::vector<wchar_t> maxBuf(static_cast<size_t>(kCmMaxListChars), L'\0');
        const wchar_t expected[] = L"\\\\?\\usb#atcap";
        std::wmemcpy(maxBuf.data(), expected, _countof(expected));
        out[0] = L'X';
        NUDDC_EXPECT_TRUE(SelectFirstDeviceInterfaceFromMultiSz(
            maxBuf.data(), maxBuf.size(), out, _countof(out)));
        NUDDC_EXPECT_EQ(std::wcscmp(out, expected), 0);
    }
}

NUDDC_TEST(V123_B2_SingleSfenceRingWrapBitExactAllModesAndHarmonic) {
    constexpr uint32_t kAllModes[5] = {
        static_cast<uint32_t>(NUDDC_SIMD_SSE2),
        static_cast<uint32_t>(NUDDC_SIMD_AVX2),
        static_cast<uint32_t>(NUDDC_SIMD_SSE2_NT),
        static_cast<uint32_t>(NUDDC_SIMD_NOSIMD),
        static_cast<uint32_t>(NUDDC_SIMD_NOSIMD_NT),
    };

    /* 1. Direct single-buffer public NT kernels (SSE2-NT & 0-SIMD-NT) across stereo/mono/null
     *    and 16B-aligned / +4B / +8B / +12B destination alignments */
    {
        const uint32_t counts[] = { 0U, 1U, 2U, 3U, 4U, 5U, 7U, 8U, 9U, 15U, 16U, 17U, 63U, 64U, 65U };
        std::vector<int32_t> srcL(80U, 0), srcR(80U, 0);
        for (uint32_t i = 0U; i < 80U; ++i) {
            srcL[i] = SampleL(i + 500U);
            srcR[i] = SampleR(i + 500U);
        }

        auto* alignedDst = static_cast<int32_t*>(_aligned_malloc((80U * 2U + 16U) * sizeof(int32_t), 64U));
        NUDDC_ASSERT_TRUE(alignedDst != nullptr);

        for (uint32_t count : counts) {
            const size_t total = static_cast<size_t>(count) * 2U + 16U;
            for (uint32_t lead = 0U; lead < 4U; ++lead) {
                const size_t dstOff = 4U + lead; /* mod 16 = 0, 4, 8, 12 bytes */
                for (int chMode = 0; chMode < 4; ++chMode) {
                    const int32_t* ch0 = (chMode == 0 || chMode == 1) ? (srcL.data() + lead) : nullptr;
                    const int32_t* ch1 = (chMode == 0 || chMode == 2) ? (srcR.data() + lead) : nullptr;

                    std::vector<int32_t> ref(total, kCanary);
                    InterleavePcmS32_Scalar(ref.data() + dstOff, ch0, ch1, count);

                    for (StereoInterleaveFn ntFn : { &NuddcInterleavePcmS32Sse2Nt,
                                                     &NuddcInterleavePcmS32NoSimdNt }) {
                        for (size_t k = 0U; k < total; ++k) {
                            alignedDst[k] = kCanary;
                        }
                        ntFn(alignedDst + dstOff, ch0, ch1, count);
                        NUDDC_EXPECT_EQ(std::memcmp(ref.data(), alignedDst, total * sizeof(int32_t)), 0);
                    }
                }
            }
        }
        _aligned_free(alignedDst);
    }

    /* 2. All 5 SIMD modes across 16k compact ring with Harmonic Sync / Harmonic-Long buffer sizes
     *    (3072, 3528, 6144, 7056) and odd/tail sizes wrapping across the ring boundary */
    {
        constexpr uint32_t kRingCap = 16384U;
        constexpr uint32_t kCanaryWords = 16U;
        const size_t ringTotalWords = static_cast<size_t>(kRingCap) * 2U + kCanaryWords * 2U;

        auto* refMem = static_cast<int32_t*>(_aligned_malloc(ringTotalWords * sizeof(int32_t), 64U));
        auto* dutMem = static_cast<int32_t*>(_aligned_malloc(ringTotalWords * sizeof(int32_t), 64U));
        NUDDC_ASSERT_TRUE(refMem != nullptr && dutMem != nullptr);

        int32_t* refRing = refMem + kCanaryWords;
        int32_t* dutRing = dutMem + kCanaryWords;

        constexpr uint32_t kMaxBlock = 7056U;
        std::vector<int32_t> srcL(kMaxBlock + 4U, 0), srcR(kMaxBlock + 4U, 0);
        for (uint32_t i = 0U; i < kMaxBlock + 4U; ++i) {
            srcL[i] = SampleL(i + 12345U);
            srcR[i] = SampleR(i + 12345U);
        }

        struct WrapCase {
            uint64_t writeIdx;
            uint32_t frames;
            int      chMode; /* 0=stereo, 1=monoL, 2=monoR, 3=nullBoth */
        };
        const WrapCase wrapCases[] = {
            /* Harmonic 48k/96k/192k (3072): odd & even wrap splits */
            { 16383ULL, 3072U, 0 },
            { 16384ULL - 13ULL, 3072U, 0 },
            { 16384ULL - 1536ULL, 3072U, 1 },
            /* Harmonic 44.1k (3528): odd & even wrap splits */
            { 16384ULL - 1ULL, 3528U, 0 },
            { 16384ULL - 7ULL, 3528U, 0 },
            { 16384ULL - 1765ULL, 3528U, 2 },
            { 16384ULL - 3527ULL, 3528U, 3 },
            /* Harmonic-Long 48k+ (6144) & 44.1k+ (7056) with high 64-bit write indices */
            { (1ULL << 32) + 16384ULL - 5ULL, 6144U, 0 },
            { (1ULL << 32) + 16384ULL - 3073ULL, 7056U, 0 },
            { (1ULL << 32) + 16384ULL - 1025ULL, 7056U, 1 },
            { (1ULL << 32) + 16384ULL - 257ULL, 7056U, 3 },
            /* Non-wrap fast path (verify unchanged behavior on all 5 modes) */
            { 127ULL, 3528U, 0 },
            { 1024ULL, 7056U, 0 },
            /* Tiny odd wrap splits (1+1, 1+2, 3+5, 5+14) */
            { 16383ULL, 2U, 0 },
            { 16383ULL, 3U, 0 },
            { 16381ULL, 8U, 0 },
            { 16379ULL, 19U, 2 },
        };

        for (const WrapCase& wc : wrapCases) {
            const int32_t* ch0 = (wc.chMode == 0 || wc.chMode == 1) ? (srcL.data() + 1) : nullptr;
            const int32_t* ch1 = (wc.chMode == 0 || wc.chMode == 2) ? (srcR.data() + 3) : nullptr;

            for (size_t k = 0U; k < ringTotalWords; ++k) {
                refMem[k] = kCanary;
            }
            WriteInterleavedToRing(&InterleavePcmS32_Scalar,
                                   refRing,
                                   kRingCap,
                                   wc.writeIdx,
                                   ch0,
                                   ch1,
                                   wc.frames);

            for (uint32_t sm : kAllModes) {
                const StereoInterleaveFn fn = ResolvePcmS32InterleaverForMode(sm);
                NUDDC_ASSERT_TRUE(fn != nullptr);

                for (size_t k = 0U; k < ringTotalWords; ++k) {
                    dutMem[k] = kCanary;
                }
                WriteInterleavedToRing(fn, dutRing, kRingCap, wc.writeIdx, ch0, ch1, wc.frames);
                NUDDC_EXPECT_EQ(std::memcmp(refMem, dutMem, ringTotalWords * sizeof(int32_t)), 0);
            }
        }

        /* 3. WriteSilenceToRingForMode bit-exactness across all 5 SIMD modes & Harmonic wraps */
        struct SilenceCase {
            uint64_t writeIdx;
            uint32_t frames;
        };
        const uint32_t silenceWords[] = { NUDDC_SILENCE_WORD_PCM, NUDDC_SILENCE_WORD_DSD };
        const SilenceCase silenceCases[] = {
            { 16383ULL, 3528U },
            { 16384ULL - 7ULL, 3072U },
            { 16384ULL - 1025ULL, 6144U },
            { 16384ULL - 3527ULL, 7056U },
            { 16383ULL, 2U },
            { 16381ULL, 11U },
            { 513ULL, 3528U },
            { 777ULL, kRingCap * 2U },
        };

        for (uint32_t sw : silenceWords) {
            for (const SilenceCase& sc : silenceCases) {
                for (size_t k = 0U; k < ringTotalWords; ++k) {
                    refMem[k] = kCanary;
                }
                const uint32_t effCount = (sc.frames >= kRingCap) ? kRingCap : sc.frames;
                const uint32_t startIdx = (sc.frames >= kRingCap)
                    ? 0U
                    : static_cast<uint32_t>(sc.writeIdx & (kRingCap - 1U));
                for (uint32_t i = 0U; i < effCount; ++i) {
                    const uint32_t pos = (startIdx + i) & (kRingCap - 1U);
                    refRing[pos * 2U]      = static_cast<int32_t>(sw);
                    refRing[pos * 2U + 1U] = static_cast<int32_t>(sw);
                }

                for (uint32_t sm : kAllModes) {
                    for (size_t k = 0U; k < ringTotalWords; ++k) {
                        dutMem[k] = kCanary;
                    }
                    WriteSilenceToRingForMode(dutRing, kRingCap, sc.writeIdx, sc.frames, sw, sm);
                    NUDDC_EXPECT_EQ(std::memcmp(refMem, dutMem, ringTotalWords * sizeof(int32_t)), 0);
                }
            }
        }

        _aligned_free(refMem);
        _aligned_free(dutMem);
    }
}

namespace {

struct ScopedPriorityClassRestore {
    DWORD origClass = NORMAL_PRIORITY_CLASS;
    bool  changed   = false;

    explicit ScopedPriorityClassRestore(DWORD newClass) noexcept {
        origClass = GetPriorityClass(GetCurrentProcess());
        if (origClass != 0U && origClass != newClass) {
            if (SetPriorityClass(GetCurrentProcess(), newClass) != FALSE) {
                changed = true;
            }
        }
    }

    ~ScopedPriorityClassRestore() noexcept {
        if (changed && origClass != 0U) {
            (void)SetPriorityClass(GetCurrentProcess(), origClass);
        }
    }
};

struct ScopedProcessAffinityRestore {
    DWORD_PTR origProcMask = 0;
    bool      valid        = false;

    ScopedProcessAffinityRestore() noexcept {
        DWORD_PTR sysMask = 0;
        if (GetProcessAffinityMask(GetCurrentProcess(), &origProcMask, &sysMask) != FALSE &&
            origProcMask != 0) {
            valid = true;
        }
    }

    ~ScopedProcessAffinityRestore() noexcept {
        if (valid && origProcMask != 0) {
            (void)SetProcessAffinityMask(GetCurrentProcess(), origProcMask);
        }
    }
};

struct ScopedHkcuSubKeyCleanup {
    std::wstring subKey;
    ~ScopedHkcuSubKeyCleanup() noexcept {
        if (!subKey.empty()) {
            (void)RegDeleteTreeW(HKEY_CURRENT_USER, subKey.c_str());
        }
    }
};

std::atomic<DWORD> g_b1CapturedWorkerTid{0U};

void MockB1CaptureTidBufferSwitch(ASIOInt32 /*idx*/, ASIOBool /*direct*/) {
    g_b1CapturedWorkerTid.store(GetCurrentThreadId(), std::memory_order_release);
}

}  // namespace

NUDDC_TEST(V123_B1_NoMmcssGuardsAutoFollowAndLiveFallback) {
    /* 1. ShouldUseDedicatedCoreNoMmcss 5-guard full truth table (incl. BELOW/ABOVE_NORMAL trap) */
    {
        NUDDC_EXPECT_TRUE(IsHighOrRealtimePriorityClass(HIGH_PRIORITY_CLASS));
        NUDDC_EXPECT_TRUE(IsHighOrRealtimePriorityClass(REALTIME_PRIORITY_CLASS));
        NUDDC_EXPECT_FALSE(IsHighOrRealtimePriorityClass(NORMAL_PRIORITY_CLASS));
        NUDDC_EXPECT_FALSE(IsHighOrRealtimePriorityClass(IDLE_PRIORITY_CLASS));
        /* Win32 numerical trap: BELOW_NORMAL (0x4000) and ABOVE_NORMAL (0x8000) > HIGH (0x80) */
        NUDDC_EXPECT_FALSE(IsHighOrRealtimePriorityClass(BELOW_NORMAL_PRIORITY_CLASS));
        NUDDC_EXPECT_FALSE(IsHighOrRealtimePriorityClass(ABOVE_NORMAL_PRIORITY_CLASS));
        NUDDC_EXPECT_FALSE(IsHighOrRealtimePriorityClass(0U));

        NUDDC_EXPECT_TRUE(ShouldUseDedicatedCoreNoMmcss(
            true, true, 4U, HIGH_PRIORITY_CLASS, true, true));
        NUDDC_EXPECT_TRUE(ShouldUseDedicatedCoreNoMmcss(
            true, true, 16U, REALTIME_PRIORITY_CLASS, true, true));

        /* Flip each individual guard off -> MUST be false */
        NUDDC_EXPECT_FALSE(ShouldUseDedicatedCoreNoMmcss(
            false, true, 8U, HIGH_PRIORITY_CLASS, true, true));
        NUDDC_EXPECT_FALSE(ShouldUseDedicatedCoreNoMmcss(
            true, false, 8U, HIGH_PRIORITY_CLASS, true, true));
        NUDDC_EXPECT_FALSE(ShouldUseDedicatedCoreNoMmcss(
            true, true, 3U, HIGH_PRIORITY_CLASS, true, true));
        NUDDC_EXPECT_FALSE(ShouldUseDedicatedCoreNoMmcss(
            true, true, 8U, NORMAL_PRIORITY_CLASS, true, true));
        NUDDC_EXPECT_FALSE(ShouldUseDedicatedCoreNoMmcss(
            true, true, 8U, BELOW_NORMAL_PRIORITY_CLASS, true, true));
        NUDDC_EXPECT_FALSE(ShouldUseDedicatedCoreNoMmcss(
            true, true, 8U, ABOVE_NORMAL_PRIORITY_CLASS, true, true));
        NUDDC_EXPECT_FALSE(ShouldUseDedicatedCoreNoMmcss(
            true, true, 8U, HIGH_PRIORITY_CLASS, false, true));
        NUDDC_EXPECT_FALSE(ShouldUseDedicatedCoreNoMmcss(
            true, true, 8U, HIGH_PRIORITY_CLASS, true, false));
    }

    /* 2. ResolveAutoFollowTargetCpu truth table (multi-core, x64/x86 single-core, #0/#1, OOR) */
    {
        /* Multi-core mask: preserve requestedCpu or defaultCpu (Public Edition default=UNCHANGED) */
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true, 0xFFULL, 64U),
                        NUDDC_CPU_UNCHANGED);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, 2U, true, 0x3ULL, 64U), 2U);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(5U, NUDDC_CPU_UNCHANGED, true, 0xFFULL, 64U), 5U);

        /* Single-core mask: auto-follow exact CPU regardless of requestedCpu / defaultCpu */
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true, (1ULL << 0), 64U), 0U);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(4U, NUDDC_CPU_UNCHANGED, true, (1ULL << 1), 64U), 1U);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true, (1ULL << 5), 64U), 5U);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(2U, NUDDC_CPU_UNCHANGED, true, (1ULL << 7), 64U), 7U);

        /* x86 bit 31 valid vs bit 32 out-of-range; x64 bit 63 valid */
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true, (1ULL << 31), 32U), 31U);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true, (1ULL << 32), 32U),
                        NUDDC_CPU_UNCHANGED);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(3U, NUDDC_CPU_UNCHANGED, true, (1ULL << 32), 32U), 3U);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true, (1ULL << 63), 64U), 63U);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true, (1ULL << 63), 128U), 63U);

        /* Unavailable / zero procMask / zero maskBits -> fallback cleanly */
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, false, (1ULL << 4), 64U),
                        NUDDC_CPU_UNCHANGED);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(4U, NUDDC_CPU_UNCHANGED, false, (1ULL << 2), 64U), 4U);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true, 0ULL, 64U),
                        NUDDC_CPU_UNCHANGED);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true, (1ULL << 3), 0U),
                        NUDDC_CPU_UNCHANGED);

        /* A-4: 2-bit dedicated-RT + control-core ProcessDefaultCpuSets split */
        const uint64_t maskCpu2AndCtrl4 = (1ULL << 2) | (1ULL << 4);
        const uint64_t maskCpu5AndCtrl4 = (1ULL << 5) | (1ULL << 4);
        const uint64_t ctrl4Set         = (1ULL << 4);
        /* Default CPU #2 allowed in 0x14 and not on ctrl #4 -> stays #2 */
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, 2U, true, maskCpu2AndCtrl4, 64U, ctrl4Set), 2U);
        /* Non-default RT CPU #5 (0x30) with UNCHANGED(2) -> auto-follows #5 instead of ctrl #4 */
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, 2U, true, maskCpu5AndCtrl4, 64U, ctrl4Set), 5U);
        /* Public Edition default (UNCHANGED) with 2-bit RT+control split -> auto-follows dedicated RT core */
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true, maskCpu2AndCtrl4, 64U, ctrl4Set), 2U);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true, maskCpu5AndCtrl4, 64U, ctrl4Set), 5U);
        /* Explicit target outside 0x14 (e.g. #3) -> auto-follows dedicated RT bit #2 */
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(3U, 2U, true, maskCpu2AndCtrl4, 64U, ctrl4Set), 2U);
        /* Explicit target colliding with ctrl #4 -> auto-follows dedicated RT bit #2 */
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(4U, 2U, true, maskCpu2AndCtrl4, 64U, ctrl4Set), 2U);
        /* Normal multi-core mask without ProcessDefaultCpuSets -> does NOT auto-follow */
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, 2U, true, maskCpu5AndCtrl4, 64U, 0ULL), 2U);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true, maskCpu5AndCtrl4, 64U, 0ULL),
                        NUDDC_CPU_UNCHANGED);
        /* 3-bit mask with 1-bit ctrl set leaves 2 bits -> ambiguous, preserves requested/default */
        const uint64_t mask3Bits = (1ULL << 3) | (1ULL << 4) | (1ULL << 5);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, 2U, true, mask3Bits, 64U, ctrl4Set), 2U);
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true, mask3Bits, 64U, ctrl4Set),
                        NUDDC_CPU_UNCHANGED);
        /* x86 32-bit maskBits boundary: high bit >= 32 masked out cleanly */
        NUDDC_EXPECT_EQ(ResolveAutoFollowTargetCpu(NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, true,
                                                   (1ULL << 3) | (1ULL << 4) | (1ULL << 33), 32U, ctrl4Set), 3U);
    }

    /* 3. Isolated HKCU strict REG_DWORD == 1 opt-in reader test (rejects REG_SZ / REG_QWORD) */
    {
        wchar_t keyBuf[128] = {};
        swprintf_s(keyBuf,
                   L"Software\\NuddcUnofficial\\_UnitTest_B1_%lu_%llu",
                   static_cast<unsigned long>(GetCurrentProcessId()),
                   static_cast<unsigned long long>(GetTickCount64()));
        ScopedHkcuSubKeyCleanup regCleanup{ keyBuf };

        /* Absent key -> false */
        NUDDC_EXPECT_FALSE(QueryNoMmcssDedicatedCoreOptInFromSubKey(keyBuf));
        NUDDC_EXPECT_FALSE(QueryNoMmcssDedicatedCoreOptInFromSubKey(nullptr));
        NUDDC_EXPECT_FALSE(QueryNoMmcssDedicatedCoreOptInFromSubKey(L""));

        HKEY hKey = nullptr;
        NUDDC_ASSERT_TRUE(RegCreateKeyExW(HKEY_CURRENT_USER, keyBuf, 0, nullptr, 0,
                                          KEY_SET_VALUE | KEY_QUERY_VALUE, nullptr, &hKey, nullptr) ==
                          ERROR_SUCCESS);

        /* Absent value -> false */
        NUDDC_EXPECT_FALSE(QueryNoMmcssDedicatedCoreOptInFromSubKey(keyBuf));

        /* REG_DWORD = 1 -> true */
        DWORD dwVal = 1U;
        NUDDC_ASSERT_TRUE(RegSetValueExW(hKey, L"NoMmcssDedicatedCore", 0, REG_DWORD,
                                         reinterpret_cast<const BYTE*>(&dwVal), sizeof(dwVal)) ==
                          ERROR_SUCCESS);
        NUDDC_EXPECT_TRUE(QueryNoMmcssDedicatedCoreOptInFromSubKey(keyBuf));

        /* REG_DWORD = 0 -> false */
        dwVal = 0U;
        NUDDC_ASSERT_TRUE(RegSetValueExW(hKey, L"NoMmcssDedicatedCore", 0, REG_DWORD,
                                         reinterpret_cast<const BYTE*>(&dwVal), sizeof(dwVal)) ==
                          ERROR_SUCCESS);
        NUDDC_EXPECT_FALSE(QueryNoMmcssDedicatedCoreOptInFromSubKey(keyBuf));

        /* REG_DWORD = 2 -> false */
        dwVal = 2U;
        NUDDC_ASSERT_TRUE(RegSetValueExW(hKey, L"NoMmcssDedicatedCore", 0, REG_DWORD,
                                         reinterpret_cast<const BYTE*>(&dwVal), sizeof(dwVal)) ==
                          ERROR_SUCCESS);
        NUDDC_EXPECT_FALSE(QueryNoMmcssDedicatedCoreOptInFromSubKey(keyBuf));

        /* REG_SZ "1" -> false (strict RRF_RT_REG_DWORD rejection) */
        const wchar_t szOne[] = L"1";
        NUDDC_ASSERT_TRUE(RegSetValueExW(hKey, L"NoMmcssDedicatedCore", 0, REG_SZ,
                                         reinterpret_cast<const BYTE*>(szOne), sizeof(szOne)) ==
                          ERROR_SUCCESS);
        NUDDC_EXPECT_FALSE(QueryNoMmcssDedicatedCoreOptInFromSubKey(keyBuf));

        /* REG_QWORD 1 -> false (strict RRF_RT_REG_DWORD rejection) */
        const uint64_t qwOne = 1ULL;
        NUDDC_ASSERT_TRUE(RegSetValueExW(hKey, L"NoMmcssDedicatedCore", 0, REG_QWORD,
                                         reinterpret_cast<const BYTE*>(&qwOne), sizeof(qwOne)) ==
                          ERROR_SUCCESS);
        NUDDC_EXPECT_FALSE(QueryNoMmcssDedicatedCoreOptInFromSubKey(keyBuf));

        RegCloseKey(hKey);
    }

    /* 4. VerifyCurrentThreadHardPinnedToCpu boundary & non-mutation checks */
    {
        NUDDC_EXPECT_FALSE(VerifyCurrentThreadHardPinnedToCpu(0U));
        NUDDC_EXPECT_FALSE(VerifyCurrentThreadHardPinnedToCpu(1U));
        NUDDC_EXPECT_FALSE(VerifyCurrentThreadHardPinnedToCpu(static_cast<uint32_t>(sizeof(DWORD_PTR) * 8U)));
        NUDDC_EXPECT_FALSE(VerifyCurrentThreadHardPinnedToCpu(NUDDC_CPU_UNCHANGED));
    }

    /* 5. Live worker thread end-to-end verification under explicit HIGH_PRIORITY_CLASS + HARDWS_MIN */
    {
        ScopedPriorityClassRestore   prioGuard(HIGH_PRIORITY_CLASS);
        ScopedProcessAffinityRestore affGuard;
        NUDDC_ASSERT_TRUE(affGuard.valid);

        (void)TryExpandProcessWorkingSet(0U);
        const DWORD  activePrio = GetPriorityClass(GetCurrentProcess());
        const bool   hardWsOn   = IsProcessHardWsMinEnabled();
        const DWORD  cpuCountG0 = GetActiveProcessorCount(0);
        constexpr uint32_t kMaxMaskBits = static_cast<uint32_t>(sizeof(DWORD_PTR) * 8U);

        /* Find an isolated target core >= 3 (preferred) or >= 2 permitted in origProcMask */
        uint32_t altCore = NUDDC_CPU_UNCHANGED;
        for (uint32_t c = 3U; c < kMaxMaskBits; ++c) {
            if ((affGuard.origProcMask & (static_cast<DWORD_PTR>(1) << c)) != 0) {
                altCore = c;
                break;
            }
        }
        static_assert(kMaxMaskBits > 2U, "DWORD_PTR must cover CPU index 2");
        if (altCore == NUDDC_CPU_UNCHANGED &&
            (affGuard.origProcMask & (static_cast<DWORD_PTR>(1) << 2U)) != 0) {
            altCore = 2U;
        }
        const bool hasCpu0 = (affGuard.origProcMask & static_cast<DWORD_PTR>(1)) != 0;
        const bool hasCpu1 = (affGuard.origProcMask & (static_cast<DWORD_PTR>(1) << 1U)) != 0;
        const bool multiCoreHost = (affGuard.origProcMask & (affGuard.origProcMask - 1)) != 0;

        NUDDC_ASSERT_TRUE(IsHighOrRealtimePriorityClass(activePrio));
        NUDDC_ASSERT_TRUE(hardWsOn);

        if (cpuCountG0 >= 4U &&
            altCore != NUDDC_CPU_UNCHANGED &&
            multiCoreHost) {
            constexpr uint32_t kBlock = 256U;
            std::vector<int32_t> b0L(kBlock, 0), b1L(kBlock, 0), b0R(kBlock, 0), b1R(kBlock, 0);

            auto runWorkerProbe = [&](TestShm& shm,
                                      HANDLE hNotify,
                                      uint32_t reqCpu,
                                      bool optIn,
                                      bool memPinned,
                                      MmcssAudioThread& worker) -> bool {
                shm.hdr->Meta.SampleRateHz       = 48000U;
                shm.hdr->Meta.FormatTag          = NUDDC_FMT_PCM_S32LE;
                shm.hdr->Meta.AsioBufferFrames   = kBlock;
                shm.hdr->Meta.RingCapacityFrames = NUDDC_RING_CAPACITY_FRAMES;
                shm.hdr->Meta.RingMask           = NUDDC_RING_MASK;
                shm.hdr->Consumer.StreamState    = NUDDC_STATE_RUNNING;
                shm.hdr->Consumer.ActiveUrbMs    = 8U;
                shm.hdr->Consumer.ActiveQueueCount = 3U;
                shm.hdr->Consumer.ActiveTuningGen  = 1U;
                shm.hdr->Consumer.RequestedAsioCpu = reqCpu;
                shm.hdr->Consumer.RequestedSimdMode =
                    NUDDC_SHM_PACK_ASIO_MODE(NUDDC_SIMD_SSE2_NT, NUDDC_ASIO_BATCH_1X);
                shm.hdr->Producer.WriteFrameIndex    = 0ULL;
                shm.hdr->Producer.ProducerBlocksDone = 0ULL;
                shm.hdr->Producer.ProducerFlags      = NUDDC_PROD_FLAG_PRIMED;
                shm.hdr->Consumer.ReadFrameIndex      = 0ULL;
                shm.hdr->Consumer.SubmittedFrameIndex = 0ULL;
                ResetEvent(hNotify);
                g_b1CapturedWorkerTid.store(0U, std::memory_order_release);

                MmcssThreadConfig cfg{};
                cfg.shmHeader                 = shm.hdr;
                cfg.ringBase                  = shm.ring;
                cfg.ringCapacityFrames        = NUDDC_RING_CAPACITY_FRAMES;
                cfg.asioBufferFrames          = kBlock;
                cfg.sampleRateHz              = 48000U;
                cfg.initialUrbMs              = 8U;
                cfg.initialQueueCount         = 3U;
                cfg.hNotifyEvent              = hNotify;
                cfg.interleaveFn              = &NuddcInterleavePcmS32Sse2Nt;
                cfg.channelBuffers[0][0]      = b0L.data();
                cfg.channelBuffers[0][1]      = b1L.data();
                cfg.channelBuffers[1][0]      = b0R.data();
                cfg.channelBuffers[1][1]      = b1R.data();
                cfg.callbacks.bufferSwitch    = &MockB1CaptureTidBufferSwitch;
                cfg.noMmcssDedicatedCoreOptIn = optIn;
                cfg.memoryPinned              = memPinned;
                if (!worker.Start(cfg)) {
                    return false;
                }
                const uint64_t t0 = GetTickCount64();
                while (ShmLoadAcquire64(&shm.hdr->Producer.ProducerBlocksDone) == 0ULL &&
                       (GetTickCount64() - t0) < 2500ULL) {
                    Sleep(1U);
                }
                return ShmLoadAcquire64(&shm.hdr->Producer.ProducerBlocksDone) > 0ULL;
            };

            TestShm shm;
            NUDDC_ASSERT_TRUE(shm.raw != nullptr);
            HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            NUDDC_ASSERT_TRUE(hNotify != nullptr);

            /* (1) Default OFF -> stays on standard MMCSS even when pinned on altCore */
            {
                MmcssAudioThread worker;
                NUDDC_ASSERT_TRUE(runWorkerProbe(shm, hNotify, altCore, false, true, worker));
                NUDDC_EXPECT_FALSE(worker.IsUsingNoMmcss());
                NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex), altCore);
                worker.Stop();
            }

            /* (2) Opt-in ON with memoryPinned=false -> Guard #5 forces standard MMCSS */
            {
                MmcssAudioThread worker;
                NUDDC_ASSERT_TRUE(runWorkerProbe(shm, hNotify, altCore, true, false, worker));
                NUDDC_EXPECT_FALSE(worker.IsUsingNoMmcss());
                NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex), altCore);
                worker.Stop();
            }

            /* (3) Single-core process pinned to altCore (>= 3): auto-follow + NO-MMCSS activates
             *     and survives a live tuning update without dropping out of NO-MMCSS */
            {
                NUDDC_ASSERT_TRUE(SetProcessAffinityMask(
                    GetCurrentProcess(), static_cast<DWORD_PTR>(1) << altCore) != FALSE);
                MmcssAudioThread worker;
                NUDDC_ASSERT_TRUE(runWorkerProbe(shm, hNotify, NUDDC_CPU_UNCHANGED, true, true, worker));
                NUDDC_EXPECT_TRUE(worker.IsUsingNoMmcss());
                NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex), altCore);

                /* Live tuning update (SIMD switch) must preserve NO-MMCSS on isolated core */
                const uint64_t wBefore = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
                ShmStoreRelease32(&shm.hdr->Consumer.RequestedSimdMode,
                                  NUDDC_SHM_PACK_ASIO_MODE(NUDDC_SIMD_NOSIMD_NT, NUDDC_ASIO_BATCH_1X));
                ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 2U);
                ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, wBefore);
                ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, wBefore);
                SetEvent(hNotify);
                const uint64_t t0 = GetTickCount64();
                while (ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex) <= wBefore &&
                       (GetTickCount64() - t0) < 2000ULL) {
                    Sleep(1U);
                }
                NUDDC_EXPECT_TRUE(ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex) > wBefore);
                NUDDC_EXPECT_TRUE(worker.IsUsingNoMmcss());
                NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex), altCore);
                worker.Stop();
                NUDDC_ASSERT_TRUE(SetProcessAffinityMask(GetCurrentProcess(), affGuard.origProcMask) != FALSE);
            }

            /* (4) Low core (#0 or #1 when allowed in process mask): single-core auto-follow
             *     honestly follows #0/#1 AND Guard #2 (targetCpu >= 2) rejects NO-MMCSS.
             *     When process mask excludes #0/#1, requesting CPU #0 still rejects NO-MMCSS. */
            if (hasCpu0 || hasCpu1) {
                const uint32_t lowCpu = hasCpu0 ? 0U : 1U;
                NUDDC_ASSERT_TRUE(SetProcessAffinityMask(
                    GetCurrentProcess(), static_cast<DWORD_PTR>(1) << lowCpu) != FALSE);
                MmcssAudioThread worker;
                NUDDC_ASSERT_TRUE(runWorkerProbe(shm, hNotify, NUDDC_CPU_UNCHANGED, true, true, worker));
                NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex), lowCpu);
                NUDDC_EXPECT_FALSE(worker.IsUsingNoMmcss());
                worker.Stop();
                NUDDC_ASSERT_TRUE(SetProcessAffinityMask(GetCurrentProcess(), affGuard.origProcMask) != FALSE);
            } else {
                MmcssAudioThread worker;
                NUDDC_ASSERT_TRUE(runWorkerProbe(shm, hNotify, 0U, true, true, worker));
                NUDDC_EXPECT_FALSE(worker.IsUsingNoMmcss());
                worker.Stop();
            }

            /* (5a) Multi-core host: start in NO-MMCSS on altCore, live-switch to CPU #0 -> FallbackEnrollMmcssCold */
            {
                MmcssAudioThread worker;
                NUDDC_ASSERT_TRUE(runWorkerProbe(shm, hNotify, altCore, true, true, worker));
                NUDDC_EXPECT_TRUE(worker.IsUsingNoMmcss());
                NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex), altCore);

                const uint64_t wBefore = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
                ShmStoreRelease32(&shm.hdr->Consumer.RequestedAsioCpu, 0U);
                ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 2U);
                ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, wBefore);
                ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, wBefore);
                SetEvent(hNotify);
                const uint64_t t0 = GetTickCount64();
                while (worker.IsUsingNoMmcss() && (GetTickCount64() - t0) < 2000ULL) {
                    Sleep(1U);
                }
                NUDDC_EXPECT_FALSE(worker.IsUsingNoMmcss());
                if (hasCpu0) {
                    NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex), 0U);
                }
                worker.Stop();
            }

            /* (5b) Multi-core host: start in NO-MMCSS on altCore, live-switch to auto (UNCHANGED) -> FallbackEnrollMmcssCold */
            {
                MmcssAudioThread worker;
                NUDDC_ASSERT_TRUE(runWorkerProbe(shm, hNotify, altCore, true, true, worker));
                NUDDC_EXPECT_TRUE(worker.IsUsingNoMmcss());
                NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.ActiveAsioCpuIndex), altCore);

                const uint64_t wBefore = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
                ShmStoreRelease32(&shm.hdr->Consumer.RequestedAsioCpu, NUDDC_CPU_UNCHANGED);
                ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 2U);
                ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, wBefore);
                ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, wBefore);
                SetEvent(hNotify);
                const uint64_t t0 = GetTickCount64();
                while (worker.IsUsingNoMmcss() && (GetTickCount64() - t0) < 2000ULL) {
                    Sleep(1U);
                }
                NUDDC_EXPECT_FALSE(worker.IsUsingNoMmcss());
                worker.Stop();
            }

            /* (5c) Multi-core host: start in NO-MMCSS on altCore, externally widen thread affinity -> FallbackEnrollMmcssCold */
            {
                MmcssAudioThread worker;
                NUDDC_ASSERT_TRUE(runWorkerProbe(shm, hNotify, altCore, true, true, worker));
                NUDDC_EXPECT_TRUE(worker.IsUsingNoMmcss());
                const DWORD workerTid = g_b1CapturedWorkerTid.load(std::memory_order_acquire);
                NUDDC_ASSERT_TRUE(workerTid != 0U);

                HANDLE hWorker = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, workerTid);
                NUDDC_ASSERT_TRUE(hWorker != nullptr);
                NUDDC_ASSERT_TRUE(SetThreadAffinityMask(hWorker, affGuard.origProcMask) != 0);
                CloseHandle(hWorker);

                const uint64_t wBefore = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
                ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, 2U);
                ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, wBefore);
                ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, wBefore);
                SetEvent(hNotify);
                const uint64_t t0 = GetTickCount64();
                while (worker.IsUsingNoMmcss() && (GetTickCount64() - t0) < 2000ULL) {
                    Sleep(1U);
                }
                NUDDC_EXPECT_FALSE(worker.IsUsingNoMmcss());
                worker.Stop();
            }

            CloseHandle(hNotify);
        }
    }
}

NUDDC_TEST(Phase2_ComputeRingWatermarksAndUnrolledNoSimdExact) {
    /* 1. Verify ComputeRingWatermarks() matches the 4 legacy inline helpers bit-for-bit */
    const uint32_t rates[]    = { 44100U, 48000U, 88200U, 96000U, 176400U, 192000U, 352800U, 384000U, 705600U };
    const uint32_t bufs[]     = { 0U, 64U, 256U, 1024U, 3072U, 3528U, 4096U, 6144U, 7056U, 8192U };
    const uint32_t urbs[]     = { 1U, 4U, 8U, 16U };
    const uint32_t queues[]   = { 0U, 2U, 3U, 6U };
    const uint32_t batches[]  = { 0U, 1U, 2U, 4U, 8U };
    const uint32_t ringCaps[] = { 0U, 4096U, 16384U, 32768U, 65536U };

    for (uint32_t sr : rates) {
        for (uint32_t bf : bufs) {
            for (uint32_t urb : urbs) {
                for (uint32_t q : queues) {
                    for (uint32_t b : batches) {
                        for (uint32_t rc : ringCaps) {
                            const RingWatermarks wm = ComputeRingWatermarks(bf, urb, sr, rc, q, b);
                            const uint32_t expBatch  = ComputeEffectiveAsioBatchMultiplier(bf, urb, sr, rc, q, b);
                            const uint32_t expFloor  = ComputeUsbSafetyFloorFrames(urb, sr, q);
                            const uint32_t expTarget = ComputeTargetRingFill(bf, urb, sr, rc, q, expBatch);
                            const uint32_t expLow    = ComputeNotifyLowWaterMark(expTarget, bf, expBatch, expFloor);
                            NUDDC_EXPECT_EQ(wm.effBatchMult, expBatch);
                            NUDDC_EXPECT_EQ(wm.usbFloor, expFloor);
                            NUDDC_EXPECT_EQ(wm.targetFill, expTarget);
                            NUDDC_EXPECT_EQ(wm.lowWaterMark, expLow);
                        }
                    }
                }
            }
        }
    }

    /* 2. Verify 4x-unrolled NoSimd & NoSimdNt across all tail lengths 0..33 & 1023..1025 + null inputs */
    const uint32_t testLens[] = { 0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 9U, 15U, 16U, 17U, 31U, 32U, 33U, 1023U, 1024U, 1025U };
    for (uint32_t len : testLens) {
        std::vector<int32_t> chL(len), chR(len);
        for (uint32_t i = 0U; i < len; ++i) {
            chL[i] = static_cast<int32_t>(0x13579BDFU ^ (i * 2654435761U));
            chR[i] = static_cast<int32_t>(0x2468ACE0U ^ (i * 2246822519U));
        }
        const size_t dstElems = static_cast<size_t>(len) * 2U + 4U;
        std::vector<int32_t> outNoSimd(dstElems, 0x55555555);
        std::vector<int32_t> outNoSimdNt(dstElems, 0x55555555);
        NuddcInterleavePcmS32NoSimd(outNoSimd.data(), chL.data(), chR.data(), len);
        NuddcInterleavePcmS32NoSimdNt(outNoSimdNt.data(), chL.data(), chR.data(), len);
        for (uint32_t i = 0U; i < len; ++i) {
            NUDDC_EXPECT_EQ(outNoSimd[static_cast<size_t>(i) * 2U], chL[i]);
            NUDDC_EXPECT_EQ(outNoSimd[static_cast<size_t>(i) * 2U + 1U], chR[i]);
            NUDDC_EXPECT_EQ(outNoSimdNt[static_cast<size_t>(i) * 2U], chL[i]);
            NUDDC_EXPECT_EQ(outNoSimdNt[static_cast<size_t>(i) * 2U + 1U], chR[i]);
        }
        /* Guard tail sentinels untouched */
        for (size_t g = static_cast<size_t>(len) * 2U; g < dstElems; ++g) {
            NUDDC_EXPECT_EQ(outNoSimd[g], 0x55555555);
            NUDDC_EXPECT_EQ(outNoSimdNt[g], 0x55555555);
        }
    }

    /* 3. Verify 10 MHz 32-bit ReadInterpolatedPosition fast-path cap across standard audio rates */
    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);
    shm.hdr->Meta.QpcFrequencyHz = 10000000ULL;
    LARGE_INTEGER nowLi{};
    QueryPerformanceCounter(&nowLi);
    const uint64_t staleDpcQpc = (static_cast<uint64_t>(nowLi.QuadPart) > 10000000ULL)
        ? (static_cast<uint64_t>(nowLi.QuadPart) - 10000000ULL)
        : 1ULL;
    const uint32_t fastRates[] = { 44100U, 48000U, 88200U, 96000U, 176400U, 192000U, 352800U, 384000U, 705600U, 768000U };
    for (uint32_t sr : fastRates) {
        MmcssAudioThread reader;
        ShmStoreRelease32(&shm.hdr->Consumer.TimingSeq, 2U);
        ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 100000ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, staleDpcQpc);
        const TimingSnapshot snap = reader.ReadInterpolatedPosition(shm.hdr, sr);
        const uint64_t expectedMaxExtra = (32ULL * static_cast<uint64_t>(sr)) / 1000ULL;
        NUDDC_EXPECT_EQ(snap.samplePosition, 100000ULL + expectedMaxExtra);
    }
}

NUDDC_TEST(RT6_TebTidHotPeSectionsRtStackLockAndDosDeviceDiscovery) {
    /* 1. [RT6-6d-i] 1-instruction TEB UniqueThread matches GetCurrentThreadId on main & worker threads */
    NUDDC_EXPECT_EQ(ReadCurrentThreadIdFast(), GetCurrentThreadId());
    {
        struct TidCheckCtx {
            DWORD fastTid = 0U;
            DWORD winTid  = 0U;
        } ctx{};
        HANDLE hThr = CreateThread(
            nullptr, 0U,
            [](LPVOID p) -> DWORD {
                auto* c = static_cast<TidCheckCtx*>(p);
                c->fastTid = ReadCurrentThreadIdFast();
                c->winTid  = GetCurrentThreadId();
                return 0U;
            },
            &ctx, 0U, nullptr);
        NUDDC_ASSERT_TRUE(hThr != nullptr);
        WaitForSingleObject(hThr, 5000U);
        CloseHandle(hThr);
        NUDDC_EXPECT_NE(ctx.winTid, static_cast<DWORD>(0U));
        NUDDC_EXPECT_EQ(ctx.fastTid, ctx.winTid);
    }

    /* 2. [A4d] Tear-free 64-bit SHM helpers round-trip across high-bit patterns (x86 direct SSE2 reg & x64) */
    {
        alignas(8) volatile uint64_t slot = 0ULL;
        const uint64_t patterns[] = {
            0ULL,
            0x00000000FFFFFFFFULL,
            0xFFFFFFFF00000000ULL,
            0x1122334455667788ULL,
            0x80000000FEDCBA98ULL,
            0xFFFFFFFFFFFFFFFFULL
        };
        for (uint64_t pat : patterns) {
            ShmStoreRelaxed64(&slot, pat);
            NUDDC_EXPECT_EQ(ShmLoadAcquire64(&slot), pat);
            ShmStoreRelease64(&slot, ~pat);
            NUDDC_EXPECT_EQ(ShmLoadAcquire64(&slot), ~pat);
        }
    }

    /* 3. [RT5-4 / A3] Live HMODULE FindPeHotSectionsFromImage + RefcountedCodePin multi-section symmetry */
    {
        HMODULE hSelf = GetModuleHandleW(nullptr);
        NUDDC_ASSERT_TRUE(hSelf != nullptr);

        ModuleHotSections liveSecs{};
        NUDDC_ASSERT_TRUE(FindPeHotSectionsFromImage(hSelf, 0U, liveSecs));
        NUDDC_EXPECT_GE(liveSecs.count, static_cast<size_t>(1U));
        NUDDC_EXPECT_LE(liveSecs.count, ModuleHotSections::kMaxSpans);
        NUDDC_EXPECT_TRUE(liveSecs.spans[0].base != nullptr);
        NUDDC_EXPECT_GE(liveSecs.spans[0].bytes, static_cast<size_t>(4096U));

        /* Verify strict 4 KB page non-overlap across all returned hot spans */
        for (size_t i = 0U; i < liveSecs.count; ++i) {
            const uintptr_t aStart = reinterpret_cast<uintptr_t>(liveSecs.spans[i].base) & ~static_cast<uintptr_t>(4095U);
            const uintptr_t aEnd   = (reinterpret_cast<uintptr_t>(liveSecs.spans[i].base) + liveSecs.spans[i].bytes - 1U) & ~static_cast<uintptr_t>(4095U);
            for (size_t j = i + 1U; j < liveSecs.count; ++j) {
                const uintptr_t bStart = reinterpret_cast<uintptr_t>(liveSecs.spans[j].base) & ~static_cast<uintptr_t>(4095U);
                const uintptr_t bEnd   = (reinterpret_cast<uintptr_t>(liveSecs.spans[j].base) + liveSecs.spans[j].bytes - 1U) & ~static_cast<uintptr_t>(4095U);
                NUDDC_EXPECT_FALSE(aStart <= bEnd && bStart <= aEnd);
            }
        }

        RefcountedCodePin pin;
        NUDDC_ASSERT_TRUE(pin.AcquireForModule(hSelf));
        NUDDC_EXPECT_EQ(pin.GetRefCount(), 1U);
        NUDDC_EXPECT_TRUE(pin.IsPinned());
        NUDDC_EXPECT_GE(pin.GetPinnedSpanCount(), static_cast<size_t>(1U));
        NUDDC_EXPECT_GE(pin.GetPinnedBytes(), liveSecs.spans[0].bytes);
        NUDDC_ASSERT_TRUE(pin.AcquireForModule(hSelf));
        NUDDC_EXPECT_EQ(pin.GetRefCount(), 2U);
        pin.Release();
        NUDDC_EXPECT_EQ(pin.GetRefCount(), 1U);
        NUDDC_EXPECT_TRUE(pin.IsPinned());
        pin.Release();
        NUDDC_EXPECT_EQ(pin.GetRefCount(), 0U);
        NUDDC_EXPECT_FALSE(pin.IsPinned());
        NUDDC_EXPECT_EQ(pin.GetPinnedSpanCount(), static_cast<size_t>(0U));
        NUDDC_EXPECT_EQ(pin.GetPinnedBytes(), static_cast<size_t>(0U));
    }

    /* 4. [RT5-4 / A3] Synthetic PE32 AND PE32+ parsing: .text/.rdata/.data included;
     *    .rsrc/.reloc/.pdata/.tls excluded; discardable skipped; 4 KB page overlap rejected. */
    {
        auto buildAndTestSyntheticPe = [&](bool isPe64, bool overlapRdataOnTextPage, bool discardableData) {
            constexpr size_t kImgSize = 0x10000U;
            auto* img = static_cast<uint8_t*>(_aligned_malloc(kImgSize, 4096U));
            NUDDC_ASSERT_TRUE(img != nullptr);
            std::memset(img, 0, kImgSize);

            auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(img);
            dos->e_magic  = IMAGE_DOS_SIGNATURE;
            dos->e_lfanew = 0x80L;

            const size_t ntOff = static_cast<size_t>(dos->e_lfanew);
            const DWORD ntSig = IMAGE_NT_SIGNATURE;
            std::memcpy(img + ntOff, &ntSig, sizeof(ntSig));

            IMAGE_FILE_HEADER fh{};
            fh.NumberOfSections     = 7U;
            fh.SizeOfOptionalHeader = static_cast<WORD>(isPe64 ? sizeof(IMAGE_OPTIONAL_HEADER64) : sizeof(IMAGE_OPTIONAL_HEADER32));
            std::memcpy(img + ntOff + sizeof(DWORD), &fh, sizeof(fh));

            const size_t optOff = ntOff + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER);
            if (isPe64) {
                IMAGE_OPTIONAL_HEADER64 opt{};
                opt.Magic       = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
                opt.SizeOfImage = static_cast<DWORD>(kImgSize);
                std::memcpy(img + optOff, &opt, sizeof(opt));
            } else {
                IMAGE_OPTIONAL_HEADER32 opt{};
                opt.Magic       = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
                opt.SizeOfImage = static_cast<DWORD>(kImgSize);
                std::memcpy(img + optOff, &opt, sizeof(opt));
            }

            const size_t secOff = optOff + fh.SizeOfOptionalHeader;
            auto putSec = [&](size_t idx, const char* name, DWORD rva, DWORD vsize, DWORD chars) {
                IMAGE_SECTION_HEADER s{};
                std::memcpy(s.Name, name, (std::min)(std::strlen(name), static_cast<size_t>(8U)));
                s.VirtualAddress   = rva;
                s.Misc.VirtualSize = vsize;
                s.Characteristics  = chars;
                std::memcpy(img + secOff + idx * sizeof(IMAGE_SECTION_HEADER), &s, sizeof(s));
            };

            putSec(0U, ".text",  0x1000U, 0x0800U, IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ);
            putSec(1U, ".rdata", overlapRdataOnTextPage ? 0x1900U : 0x2000U, 0x0500U, IMAGE_SCN_MEM_READ);
            putSec(2U, ".data",  0x3000U, 0x0400U,
                   IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | (discardableData ? IMAGE_SCN_MEM_DISCARDABLE : 0U));
            putSec(3U, ".pdata", 0x4000U, 0x0400U, IMAGE_SCN_MEM_READ);
            putSec(4U, ".rsrc",  0x5000U, 0x0400U, IMAGE_SCN_MEM_READ);
            putSec(5U, ".reloc", 0x6000U, 0x0400U, IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_DISCARDABLE);
            putSec(6U, ".tls",   0x7000U, 0x0200U, IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE);

            ModuleHotSections secs{};
            NUDDC_ASSERT_TRUE(FindPeHotSectionsFromImage(img, kImgSize, secs));
            const size_t expectedCount = 1U + (overlapRdataOnTextPage ? 0U : 1U) + (discardableData ? 0U : 1U);
            NUDDC_EXPECT_EQ(secs.count, expectedCount);
            NUDDC_EXPECT_EQ(secs.spans[0].base, static_cast<const void*>(img + 0x1000U));
            NUDDC_EXPECT_EQ(secs.spans[0].bytes, static_cast<size_t>(0x0800U));
            if (!overlapRdataOnTextPage && !discardableData) {
                NUDDC_EXPECT_EQ(secs.spans[1].base, static_cast<const void*>(img + 0x2000U));
                NUDDC_EXPECT_EQ(secs.spans[2].base, static_cast<const void*>(img + 0x3000U));
            } else if (overlapRdataOnTextPage && !discardableData) {
                NUDDC_EXPECT_EQ(secs.spans[1].base, static_cast<const void*>(img + 0x3000U));
            }
            _aligned_free(img);
        };

        buildAndTestSyntheticPe(false, false, false);
        buildAndTestSyntheticPe(true,  false, false);
        buildAndTestSyntheticPe(false, true,  false);
        buildAndTestSyntheticPe(true,  true,  false);
        buildAndTestSyntheticPe(true,  false, true);
    }

    /* 5. [RT6-6c] ScopedRtStackLock 2-stage VirtualQuery 32 KiB stack lock & symmetric unlock */
    {
        struct StackLockResult {
            bool   locked      = false;
            size_t lockedBytes = 0U;
            bool   pageAligned = false;
            bool   unlockedOk  = false;
        } res{};

        HANDLE hThr = CreateThread(
            nullptr, 64U * 1024U,
            [](LPVOID p) -> DWORD {
                auto* r = static_cast<StackLockResult*>(p);
                ScopedRtStackLock lock;
                r->locked      = lock.LockCurrentThreadStackPages(ScopedRtStackLock::kDefaultStackLockBytes);
                r->lockedBytes = lock.LockedBytes();
                r->pageAligned = (reinterpret_cast<uintptr_t>(lock.LockedBase()) & 4095U) == 0U;
                lock.Unlock();
                r->unlockedOk  = !lock.IsLocked() && (lock.LockedBytes() == 0U);
                return 0U;
            },
            &res, 0U, nullptr);
        NUDDC_ASSERT_TRUE(hThr != nullptr);
        WaitForSingleObject(hThr, 5000U);
        CloseHandle(hThr);
        NUDDC_EXPECT_TRUE(res.locked);
        NUDDC_EXPECT_EQ(res.lockedBytes, static_cast<size_t>(32U * 1024U));
        NUDDC_EXPECT_TRUE(res.pageAligned);
        NUDDC_EXPECT_TRUE(res.unlockedOk);
    }

    /* 6. [RT6-1] QueryDosDeviceW 2-pass discovery & access-conflict error classification */
    {
        NUDDC_EXPECT_TRUE(IsNuddcAccessConflictError(ERROR_SHARING_VIOLATION));
        NUDDC_EXPECT_TRUE(IsNuddcAccessConflictError(ERROR_BUSY));
        NUDDC_EXPECT_TRUE(IsNuddcAccessConflictError(ERROR_ACCESS_DENIED));
        NUDDC_EXPECT_FALSE(IsNuddcAccessConflictError(ERROR_FILE_NOT_FOUND));
        NUDDC_EXPECT_FALSE(IsNuddcAccessConflictError(ERROR_PATH_NOT_FOUND));

        const wchar_t dosList[] =
            L"COM1\0"
            L"USB#VID_9999&PID_0001#generic#{6e3d7a41-9b12-4f8c-a310-20b130660001}\0"
            L"USB#VID_20B1&PID_3066#0001#{6E3D7A41-9B12-4F8C-A310-20B130660001}\0"
            L"GLOBALROOT\0";
        const size_t totalChars = sizeof(dosList) / sizeof(dosList[0]);
        wchar_t outPath[256]{};

        /* Pass 0 prioritizes VID_20B1&PID_3066 even when listed after a generic GUID entry */
        NUDDC_ASSERT_TRUE(SelectNuddcDosDeviceFromQueryBuffer(dosList, totalChars, totalChars, 0U, outPath, _countof(outPath)));
        NUDDC_EXPECT_EQ(std::wcscmp(outPath, L"\\\\?\\USB#VID_20B1&PID_3066#0001#{6E3D7A41-9B12-4F8C-A310-20B130660001}"), 0);

        /* Pass 1 returns remaining GUID fallback at index 1 */
        NUDDC_ASSERT_TRUE(SelectNuddcDosDeviceFromQueryBuffer(dosList, totalChars, totalChars, 1U, outPath, _countof(outPath)));
        NUDDC_EXPECT_EQ(std::wcscmp(outPath, L"\\\\?\\USB#VID_9999&PID_0001#generic#{6e3d7a41-9b12-4f8c-a310-20b130660001}"), 0);

        /* Index 2 out of range; writtenChars > bufCap clamped safely without OOB read */
        NUDDC_EXPECT_FALSE(SelectNuddcDosDeviceFromQueryBuffer(dosList, totalChars + 999U, totalChars, 2U, outPath, _countof(outPath)));
        NUDDC_EXPECT_TRUE(SelectNuddcDosDeviceFromQueryBuffer(dosList, totalChars + 999U, totalChars, 0U, outPath, _countof(outPath)));

        /* Unterminated trailing buffer rejected cleanly */
        const wchar_t unterm[] = { L'U', L'S', L'B', L'#', L'{', L'6', L'e', L'3', L'd' };
        NUDDC_EXPECT_FALSE(SelectNuddcDosDeviceFromQueryBuffer(unterm, sizeof(unterm) / sizeof(unterm[0]), sizeof(unterm) / sizeof(unterm[0]), 0U, outPath, _countof(outPath)));
    }
}

NUDDC_TEST(A3_TryExtrapolateFrames10MHzU32BoundariesAndCl0Layout) {
    /* 1. Exact 64-bit reference parity across 0..320000 ticks and 44.1k..1 MHz rates */
    const uint64_t validTicks[] = {
        0ULL, 1ULL, 9ULL, 10ULL, 99ULL, 100ULL, 999ULL, 1000ULL,
        12345ULL, 99999ULL, 100000ULL, 160000ULL, 240000ULL, 319999ULL, 320000ULL
    };
    const uint32_t validRates[] = {
        0U, 100U, 44100U, 48000U, 88200U, 96000U, 176400U, 192000U,
        352800U, 384000U, 705600U, 768000U, 1000000U
    };

    for (uint32_t rateHz : validRates) {
        for (uint64_t ticks : validTicks) {
            uint32_t outFrames = 0xDEADBEEFU;
            NUDDC_EXPECT_TRUE(TryExtrapolateFrames10MHzU32(ticks, rateHz, outFrames));
            const uint64_t ref64 = (ticks * static_cast<uint64_t>(rateHz)) / 10000000ULL;
            NUDDC_EXPECT_EQ(static_cast<uint64_t>(outFrames), ref64);
        }
    }

    /* Max U32 product boundary: 320,000 * 10,000 = 3,200,000,000 <= UINT32_MAX */
    {
        uint32_t maxOut = 0U;
        NUDDC_EXPECT_TRUE(TryExtrapolateFrames10MHzU32(320000ULL, 1000000U, maxOut));
        NUDDC_EXPECT_EQ(maxOut, 32000U);
    }

    /* 2. Fallback conditions MUST return false and zero outExtraFrames (zero U32 truncation) */
    const uint64_t overTicks[] = {
        320001ULL, 320002ULL, 10000000ULL, 0x100000000ULL, 0x100000000ULL + 1000ULL, UINT64_MAX
    };
    for (uint64_t ticks : overTicks) {
        for (uint32_t rateHz : { 44100U, 48000U, 384000U, 1000000U }) {
            uint32_t outFrames = 12345U;
            NUDDC_EXPECT_FALSE(TryExtrapolateFrames10MHzU32(ticks, rateHz, outFrames));
            NUDDC_EXPECT_EQ(outFrames, 0U);
        }
    }

    /* > 1 MHz rates -> fallback */
    for (uint32_t highRate : { 1000100U, 1411200U, 1536000U, 2822400U, UINT32_MAX }) {
        for (uint64_t ticks : { 0ULL, 1000ULL, 320000ULL }) {
            uint32_t outFrames = 12345U;
            NUDDC_EXPECT_FALSE(TryExtrapolateFrames10MHzU32(ticks, highRate, outFrames));
            NUDDC_EXPECT_EQ(outFrames, 0U);
        }
    }

    /* Non-multiple-of-100 Hz rates -> fallback */
    for (uint32_t oddRate : { 1U, 50U, 99U, 44099U, 44101U, 48050U, 96001U, 384001U, 999999U }) {
        for (uint64_t ticks : { 0ULL, 1000ULL, 320000ULL }) {
            uint32_t outFrames = 12345U;
            NUDDC_EXPECT_FALSE(TryExtrapolateFrames10MHzU32(ticks, oddRate, outFrames));
            NUDDC_EXPECT_EQ(outFrames, 0U);
        }
    }

    /* 3. ReadInterpolatedPosition live fallback verification at 10 MHz QPC for non-100-mult & >1 MHz */
    {
        TestShm shm;
        NUDDC_ASSERT_TRUE(shm.raw != nullptr);
        shm.hdr->Meta.QpcFrequencyHz = 10000000ULL;
        LARGE_INTEGER nowLi{};
        QueryPerformanceCounter(&nowLi);
        const uint64_t staleQpc = (static_cast<uint64_t>(nowLi.QuadPart) > 10000000ULL)
            ? (static_cast<uint64_t>(nowLi.QuadPart) - 10000000ULL)
            : 1ULL;
        for (uint32_t sr : { 44101U, 48050U, 1000000U, 1000100U, 1536000U }) {
            MmcssAudioThread reader;
            ShmStoreRelease32(&shm.hdr->Consumer.TimingSeq, 2U);
            ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 200000ULL);
            ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, staleQpc);
            const TimingSnapshot snap = reader.ReadInterpolatedPosition(shm.hdr, sr);
            const uint64_t expectedExtra = (32ULL * static_cast<uint64_t>(sr)) / 1000ULL;
            NUDDC_EXPECT_EQ(snap.samplePosition, 200000ULL + expectedExtra);
        }
    }

    /* 4. MmcssThreadConfig CL0 packing verification */
    NUDDC_EXPECT_LE(offsetof(MmcssThreadConfig, hNotifyEvent) + sizeof(HANDLE), static_cast<size_t>(64U));
    NUDDC_EXPECT_LE(offsetof(MmcssThreadConfig, channelBuffers) + sizeof(MmcssThreadConfig::channelBuffers),
                    static_cast<size_t>(64U));
    NUDDC_EXPECT_EQ(MmcssAudioThread::GetCacheLineOffsets().cfg, static_cast<size_t>(0U));
}

NUDDC_TEST(A3_NoSimdAndNoSimdNtZeroTo17StereoMonoCanaryGuard) {
    constexpr uint32_t kMaxLen = 17U;
    std::vector<int32_t> srcL(32U, 0);
    std::vector<int32_t> srcR(32U, 0);
    for (uint32_t i = 0U; i < 32U; ++i) {
        srcL[i] = SampleL(i + 900U);
        srcR[i] = SampleR(i + 900U);
    }

    constexpr size_t kBufElems = (kMaxLen * 2U) + 24U;
    auto* bufRef      = static_cast<int32_t*>(_aligned_malloc(kBufElems * sizeof(int32_t), 64U));
    auto* bufNoSimd   = static_cast<int32_t*>(_aligned_malloc(kBufElems * sizeof(int32_t), 64U));
    auto* bufNoSimdNt = static_cast<int32_t*>(_aligned_malloc(kBufElems * sizeof(int32_t), 64U));
    NUDDC_ASSERT_TRUE(bufRef != nullptr && bufNoSimd != nullptr && bufNoSimdNt != nullptr);

    /* Exhaustively test every frame count 0..17 across all 4 alignments & stereo/mono/null modes */
    for (uint32_t len = 0U; len <= kMaxLen; ++len) {
        for (uint32_t lead = 0U; lead < 4U; ++lead) {
            const size_t dstOff = 4U + lead; /* mod-16 = 0, 4, 8, 12 bytes */
            for (int chMode = 0; chMode < 4; ++chMode) {
                const int32_t* ch0 = (chMode == 0 || chMode == 1) ? (srcL.data() + lead) : nullptr;
                const int32_t* ch1 = (chMode == 0 || chMode == 2) ? (srcR.data() + lead) : nullptr;

                for (size_t k = 0U; k < kBufElems; ++k) {
                    bufRef[k]      = kCanary;
                    bufNoSimd[k]   = kCanary;
                    bufNoSimdNt[k] = kCanary;
                }

                InterleavePcmS32_Scalar(bufRef + dstOff, ch0, ch1, len);
                NuddcInterleavePcmS32NoSimd(bufNoSimd + dstOff, ch0, ch1, len);
                NuddcInterleavePcmS32NoSimdNt(bufNoSimdNt + dstOff, ch0, ch1, len);

                NUDDC_EXPECT_EQ(std::memcmp(bufRef, bufNoSimd, kBufElems * sizeof(int32_t)), 0);
                NUDDC_EXPECT_EQ(std::memcmp(bufRef, bufNoSimdNt, kBufElems * sizeof(int32_t)), 0);

                for (size_t g = 0U; g < dstOff; ++g) {
                    NUDDC_EXPECT_EQ(bufNoSimd[g], kCanary);
                    NUDDC_EXPECT_EQ(bufNoSimdNt[g], kCanary);
                }
                for (size_t g = dstOff + static_cast<size_t>(len) * 2U; g < kBufElems; ++g) {
                    NUDDC_EXPECT_EQ(bufNoSimd[g], kCanary);
                    NUDDC_EXPECT_EQ(bufNoSimdNt[g], kCanary);
                }
            }
        }
    }

    _aligned_free(bufRef);
    _aligned_free(bufNoSimd);
    _aligned_free(bufNoSimdNt);
}

NUDDC_TEST(V127_HighRate8msQ3AsioClampPrerollAndNoMmcssVisibility) {
    /* 1. 352.8/384 kHz 8 ms x Q3 fallback clamps & Track A 4 ms x Q4 backward compat */
    NUDDC_EXPECT_EQ(GetDefaultAsioUrbMsForRate(192000U), 16U);
    NUDDC_EXPECT_EQ(GetDefaultAsioUrbMsForRate(352800U), 8U);
    NUDDC_EXPECT_EQ(GetDefaultAsioUrbMsForRate(384000U), 8U);
    NUDDC_EXPECT_EQ(GetDefaultAsioUrbMsForRate(705600U), 1U);

    NUDDC_EXPECT_EQ(ClampAsioUrbMsForRate(16U, 352800U), 8U);
    NUDDC_EXPECT_EQ(ClampAsioUrbMsForRate(16U, 384000U), 8U);
    NUDDC_EXPECT_EQ(ClampAsioUrbMsForRate(8U,  384000U), 8U);
    NUDDC_EXPECT_EQ(ClampAsioUrbMsForRate(4U,  384000U), 4U); /* Track A 4 ms backward compat */
    NUDDC_EXPECT_EQ(ClampAsioUrbMsForRate(16U, 705600U), 1U);

    NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(6U, 384000U, 8U), 3U);
    NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(4U, 384000U, 8U), 3U);
    NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(4U, 384000U, 4U), 4U);
    NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(6U, 384000U, 4U), 4U);
    NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(6U, 192000U, 16U), 6U);

    /* 2. ResolveAsioUrbAndQueueFromShm & ResolveAsioUrbAndQueueFromStats trust kernel effective values */
    {
        uint32_t u = 0U, q = 0U;
        NUDDC_EXPECT_TRUE(ResolveAsioUrbAndQueueFromShm(8U, 3U, u, q));
        NUDDC_EXPECT_EQ(u, 8U);
        NUDDC_EXPECT_EQ(q, 3U);
        NUDDC_EXPECT_TRUE(ResolveAsioUrbAndQueueFromShm(4U, 4U, u, q)); /* legacy 4 ms x Q4 */
        NUDDC_EXPECT_EQ(u, 4U);
        NUDDC_EXPECT_EQ(q, 4U);
        NUDDC_EXPECT_FALSE(ResolveAsioUrbAndQueueFromShm(0U, 3U, u, q));
        NUDDC_EXPECT_FALSE(ResolveAsioUrbAndQueueFromShm(8U, 1U, u, q));

        /* Same-rate non-WASAPI stats -> trusts kernel Effective 8ms x Q3 AND legacy 4ms x Q4 */
        NUDDC_STATS_OUT st{};
        st.StreamOwner = NUDDC_OWNER_ASIO;
        st.SampleRateHz = 384000U;
        st.CurrentTuning.UrbMs = 16U;
        st.CurrentTuning.UrbQueueCount = 3U;
        st.CurrentTuning.EffectiveUrbMs = 8U;
        st.CurrentTuning.EffectiveQueueCount = 3U;
        ResolveAsioUrbAndQueueFromStats(st, 384000U, u, q);
        NUDDC_EXPECT_EQ(u, 8U);
        NUDDC_EXPECT_EQ(q, 3U);

        st.CurrentTuning.EffectiveUrbMs = 4U;
        st.CurrentTuning.EffectiveQueueCount = 4U;
        ResolveAsioUrbAndQueueFromStats(st, 384000U, u, q);
        NUDDC_EXPECT_EQ(u, 4U);
        NUDDC_EXPECT_EQ(q, 4U);

        /* WASAPI active / WaveRT clamped stats must NOT bleed 2ms into ASIO cache */
        st.StreamOwner = NUDDC_OWNER_WASAPI;
        st.CurrentTuning.EffectiveUrbMs = 2U;
        st.CurrentTuning.EffectiveQueueCount = 3U;
        st.CurrentTuning.ClampedFlags = NUDDC_CLAMP_WAVERT_BUFFER;
        ResolveAsioUrbAndQueueFromStats(st, 384000U, u, q);
        NUDDC_EXPECT_EQ(u, 8U);
        NUDDC_EXPECT_EQ(q, 3U);

        /* Idle (SampleRateHz == 0) requesting 384k latency -> fallback 8ms x Q3 */
        st.StreamOwner = NUDDC_OWNER_NONE;
        st.SampleRateHz = 0U;
        st.CurrentTuning.EffectiveUrbMs = 16U;
        st.CurrentTuning.ClampedFlags = 0U;
        ResolveAsioUrbAndQueueFromStats(st, 384000U, u, q);
        NUDDC_EXPECT_EQ(u, 8U);
        NUDDC_EXPECT_EQ(q, 3U);
    }

    /* 3. Exact 384 kHz 8 ms x Q3 stopped USB queue (9,216 fr = 24 ms) & preroll (18,456 fr) */
    {
        const uint32_t rateHz = 384000U;
        const uint32_t urbMs  = 8U;
        const uint32_t qCount = 3U;
        const uint32_t bufFr  = 4096U;
        const uint32_t capFr  = 65536U;

        const uint32_t stoppedUsbQueueFrames =
            static_cast<uint32_t>((static_cast<uint64_t>(urbMs) * qCount * rateHz) / 1000ULL);
        NUDDC_EXPECT_EQ(stoppedUsbQueueFrames, 9216U); /* 24 ms */

        const RingWatermarks wm = ComputeRingWatermarks(bufFr, urbMs, rateHz, capFr, qCount, 1U);
        const uint32_t queueFrames =
            static_cast<uint32_t>((static_cast<uint64_t>(urbMs) * qCount * rateHz + 999ULL) / 1000ULL) + 8U;
        const uint32_t desiredPreroll =
            ((std::max)(wm.targetFill, queueFrames + wm.lowWaterMark) + 7U) & ~7U;
        NUDDC_EXPECT_EQ(desiredPreroll, 18456U);
    }

    /* 4. 352.8 kHz 8 ms x Q3 + Harmonic 7056 + Batch=2x (40 ms = 5 x 8 ms exact integer sync) */
    {
        const uint32_t rateHz = 352800U;
        const uint32_t bufFr  = ResolvePreferredBufferFramesForRate(NUDDC_PREF_BUF_HARMONIC, rateHz);
        NUDDC_EXPECT_EQ(bufFr, 7056U);
        NUDDC_EXPECT_EQ((bufFr * 2U * 1000U) / rateHz, 40U); /* 2x 7056 = 14,112 fr = exact 40 ms = 5 x 8 ms */
        const RingWatermarks wm = ComputeRingWatermarks(bufFr, 8U, rateHz, 65536U, 3U, 2U);
        NUDDC_EXPECT_EQ(wm.effBatchMult, 2U);
        NUDDC_EXPECT_LE(wm.targetFill, 32768U);
        NUDDC_EXPECT_GE(wm.lowWaterMark, wm.usbFloor);
        NUDDC_EXPECT_EQ(wm.targetFill - wm.lowWaterMark, 2U * bufFr);
    }

    /* 5. Live MmcssAudioThread NO_MMCSS_ACTIVE bit 3 default-OFF & clean exit contract */
    {
        TestShm shm;
        NUDDC_ASSERT_TRUE(shm.raw != nullptr);
        shm.hdr->Meta.SampleRateHz       = 48000U;
        shm.hdr->Meta.RingCapacityFrames = 65536U;
        shm.hdr->Meta.RingMask           = 65535U;
        shm.hdr->Meta.QpcFrequencyHz     = GetCachedQpcFrequencyHz();
        shm.hdr->Consumer.StreamState      = NUDDC_STATE_RUNNING;
        shm.hdr->Consumer.ActiveUrbMs      = 16U;
        shm.hdr->Consumer.ActiveQueueCount = 3U;
        shm.hdr->Consumer.ActiveTuningGen  = 1U;
        shm.hdr->Consumer.RequestedAsioCpu = NUDDC_CPU_UNCHANGED;
        shm.hdr->Consumer.RequestedSimdMode = NUDDC_SIMD_SSE2_NT;
        /* Seed stale NO_MMCSS_ACTIVE bit before start: default-OFF worker MUST clear bit 3! */
        ShmStoreRelease32(&shm.hdr->Producer.ProducerFlags,
                          NUDDC_PROD_FLAG_PRIMED | NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE);

        HANDLE hEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        NUDDC_ASSERT_TRUE(hEvt != nullptr);

        std::vector<int32_t> ch0A(1024U, 0), ch0B(1024U, 0), ch1A(1024U, 0), ch1B(1024U, 0);
        MmcssThreadConfig cfg{};
        cfg.shmHeader                 = shm.hdr;
        cfg.ringBase                  = NUDDC_SHM_RING_FRAMES_S32(shm.hdr);
        cfg.ringCapacityFrames        = 65536U;
        cfg.asioBufferFrames          = 1024U;
        cfg.sampleRateHz              = 48000U;
        cfg.initialUrbMs              = 16U;
        cfg.initialQueueCount         = 3U;
        cfg.hNotifyEvent              = hEvt;
        cfg.channelBuffers[0][0]      = ch0A.data();
        cfg.channelBuffers[0][1]      = ch0B.data();
        cfg.channelBuffers[1][0]      = ch1A.data();
        cfg.channelBuffers[1][1]      = ch1B.data();
        cfg.interleaveFn              = &NuddcInterleavePcmS32Sse2Nt;
        cfg.noMmcssDedicatedCoreOptIn = false;
        cfg.callbacks.bufferSwitch    = [](ASIOInt32, ASIOBool) {};

        MmcssAudioThread worker;
        NUDDC_ASSERT_TRUE(worker.Start(cfg));

        const uint64_t t0 = GetTickCount64();
        while ((ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags) & NUDDC_PROD_FLAG_WAITING) == 0U &&
               (GetTickCount64() - t0) < 2000ULL) {
            Sleep(1U);
        }
        const uint32_t armedFlags = ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags);
        NUDDC_EXPECT_NE((armedFlags & NUDDC_PROD_FLAG_PRIMED), 0U);
        NUDDC_EXPECT_NE((armedFlags & NUDDC_PROD_FLAG_WAITING), 0U);
        NUDDC_EXPECT_EQ((armedFlags & NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE), 0U);
        NUDDC_EXPECT_FALSE(worker.IsUsingNoMmcss());

        worker.Stop();
        const uint32_t stoppedFlags = ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags);
        NUDDC_EXPECT_EQ((stoppedFlags & NUDDC_PROD_FLAG_WAITING), 0U);
        NUDDC_EXPECT_EQ((stoppedFlags & NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE), 0U);
        CloseHandle(hEvt);
    }
}

NUDDC_TEST(V128_A1_ReadInterpolatedPositionIntoEquivalenceAllPaths) {
    static_assert(std::is_trivial_v<TimingSnapshot>,
                  "TimingSnapshot must remain trivial POD");

    /* Explicit value-init TimingSnapshot{} still zero-initializes both fields */
    {
        const TimingSnapshot z{};
        NUDDC_EXPECT_EQ(z.samplePosition, 0ULL);
        NUDDC_EXPECT_EQ(z.systemTimeNs, 0ULL);
    }

    constexpr uint64_t kPoisonPos = 0xDEADBEEFCAFEBABEULL;
    constexpr uint64_t kPoisonNs  = 0x1122334455667788ULL;

    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);
    LARGE_INTEGER nowLi{};
    QueryPerformanceCounter(&nowLi);
    const uint64_t nowQpc = static_cast<uint64_t>(nowLi.QuadPart);
    const uint64_t staleQpc = (nowQpc > 100000000ULL) ? (nowQpc - 100000000ULL) : 1ULL;

    /* 1. 10 MHz QPC (TimingSeq != 0): standard U32 fast rates + cold fallback rates */
    {
        shm.hdr->Meta.QpcFrequencyHz = 10000000ULL;
        const uint32_t rates[] = {
            44100U, 48000U, 88200U, 96000U, 176400U, 192000U,
            352800U, 384000U, 705600U, 768000U, 44101U, 1536000U
        };
        for (uint32_t sr : rates) {
            ShmStoreRelease32(&shm.hdr->Consumer.TimingSeq, 4U);
            ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 123456ULL);
            ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, staleQpc);

            MmcssAudioThread trackerInto;
            MmcssAudioThread trackerRet;
            TimingSnapshot outInto;
            outInto.samplePosition = kPoisonPos;
            outInto.systemTimeNs   = kPoisonNs;

            trackerInto.ReadInterpolatedPositionInto(shm.hdr, sr, outInto);
            const TimingSnapshot outRet = trackerRet.ReadInterpolatedPosition(shm.hdr, sr);

            const uint64_t expectedPos = 123456ULL + (32ULL * static_cast<uint64_t>(sr)) / 1000ULL;
            NUDDC_EXPECT_EQ(outInto.samplePosition, expectedPos);
            NUDDC_EXPECT_EQ(outInto.samplePosition, outRet.samplePosition);
            NUDDC_EXPECT_NE(outInto.systemTimeNs, kPoisonNs);
            NUDDC_EXPECT_LT(0ULL, outInto.systemTimeNs);
            NUDDC_EXPECT_GE(outRet.systemTimeNs, outInto.systemTimeNs);
            NUDDC_EXPECT_LT(outRet.systemTimeNs - outInto.systemTimeNs, 1000000000ULL);

            /* Zero dpcQpc path: exact presented frames without extrapolation */
            ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, 0ULL);
            trackerInto.ResetPositionTracking();
            trackerRet.ResetPositionTracking();
            outInto.samplePosition = kPoisonPos;
            outInto.systemTimeNs   = kPoisonNs;
            trackerInto.ReadInterpolatedPositionInto(shm.hdr, sr, outInto);
            const TimingSnapshot outZero = trackerRet.ReadInterpolatedPosition(shm.hdr, sr);
            NUDDC_EXPECT_EQ(outInto.samplePosition, 123456ULL);
            NUDDC_EXPECT_EQ(outInto.samplePosition, outZero.samplePosition);
            NUDDC_EXPECT_LT(0ULL, outInto.systemTimeNs);
        }
    }

    /* 2. Non-10 MHz QPC (ReadNon10MHzTimingCold): 24 MHz, 3.58 MHz, and tiny 10 Hz */
    {
        const uint64_t non10Freqs[] = { 24000000ULL, 3579545ULL, 10ULL };
        for (uint64_t freq : non10Freqs) {
            shm.hdr->Meta.QpcFrequencyHz = freq;
            ShmStoreRelease32(&shm.hdr->Consumer.TimingSeq, 6U);
            ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 50000ULL);
            ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, 1ULL);

            MmcssAudioThread trackerInto;
            MmcssAudioThread trackerRet;
            TimingSnapshot outInto;
            outInto.samplePosition = kPoisonPos;
            outInto.systemTimeNs   = kPoisonNs;

            trackerInto.ReadInterpolatedPositionInto(shm.hdr, 48000U, outInto);
            const TimingSnapshot outRet = trackerRet.ReadInterpolatedPosition(shm.hdr, 48000U);

            const uint64_t maxTicks = (freq * 32ULL) / 1000ULL;
            const uint64_t maxExtra = (32ULL * 48000ULL) / 1000ULL;
            const uint64_t expectedExtra =
                (maxTicks > 0ULL) ? ((maxTicks * 48000ULL) / freq) : maxExtra;
            const uint64_t expectedPos = 50000ULL + expectedExtra;
            NUDDC_EXPECT_EQ(outInto.samplePosition, expectedPos);
            NUDDC_EXPECT_EQ(outInto.samplePosition, outRet.samplePosition);
            NUDDC_EXPECT_NE(outInto.systemTimeNs, kPoisonNs);
            NUDDC_EXPECT_LT(0ULL, outInto.systemTimeNs);
            NUDDC_EXPECT_GE(outRet.systemTimeNs, outInto.systemTimeNs);
        }
    }

    /* 3. Legacy TimingSeq == 0U (ReadLegacyTimingSnapshotCold) for both 10 MHz and 24 MHz */
    {
        for (uint64_t freq : { 10000000ULL, 24000000ULL }) {
            shm.hdr->Meta.QpcFrequencyHz = freq;
            ShmStoreRelease32(&shm.hdr->Consumer.TimingSeq, 0U);
            ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 77777ULL);
            ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, staleQpc);

            MmcssAudioThread trackerInto;
            MmcssAudioThread trackerRet;
            TimingSnapshot outInto;
            outInto.samplePosition = kPoisonPos;
            outInto.systemTimeNs   = kPoisonNs;

            trackerInto.ReadInterpolatedPositionInto(shm.hdr, 48000U, outInto);
            const TimingSnapshot outRet = trackerRet.ReadInterpolatedPosition(shm.hdr, 48000U);

            const uint64_t expectedPos = 77777ULL + (32ULL * 48000ULL) / 1000ULL;
            NUDDC_EXPECT_EQ(outInto.samplePosition, expectedPos);
            NUDDC_EXPECT_EQ(outInto.samplePosition, outRet.samplePosition);
            NUDDC_EXPECT_NE(outInto.systemTimeNs, kPoisonNs);
            NUDDC_EXPECT_LT(0ULL, outInto.systemTimeNs);
        }
    }

    /* 4. Null shmHeader (ReadNullShmPositionCold) */
    {
        MmcssAudioThread trackerInto;
        MmcssAudioThread trackerRet;
        TimingSnapshot outInto;
        outInto.samplePosition = kPoisonPos;
        outInto.systemTimeNs   = kPoisonNs;

        trackerInto.ReadInterpolatedPositionInto(nullptr, 48000U, outInto);
        const TimingSnapshot outRet = trackerRet.ReadInterpolatedPosition(nullptr, 48000U);

        NUDDC_EXPECT_EQ(outInto.samplePosition, 0ULL);
        NUDDC_EXPECT_EQ(outRet.samplePosition, 0ULL);
        NUDDC_EXPECT_NE(outInto.systemTimeNs, kPoisonNs);
        NUDDC_EXPECT_LT(0ULL, outInto.systemTimeNs);
        NUDDC_EXPECT_GE(outRet.systemTimeNs, outInto.systemTimeNs);
        NUDDC_EXPECT_LT(outRet.systemTimeNs - outInto.systemTimeNs, 1000000000ULL);
    }

    /* 5. Monotonic clamp on backward jump & ResetPositionTracking */
    {
        shm.hdr->Meta.QpcFrequencyHz = 10000000ULL;
        ShmStoreRelease32(&shm.hdr->Consumer.TimingSeq, 8U);
        ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 90000ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, 0ULL);

        MmcssAudioThread tracker;
        TimingSnapshot s1{};
        TimingSnapshot s2{};
        tracker.ReadInterpolatedPositionInto(shm.hdr, 48000U, s1);
        NUDDC_EXPECT_EQ(s1.samplePosition, 90000ULL);

        ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 1000ULL);
        tracker.ReadInterpolatedPositionInto(shm.hdr, 48000U, s2);
        NUDDC_EXPECT_EQ(s2.samplePosition, 90000ULL);

        tracker.ResetPositionTracking();
        tracker.ReadInterpolatedPositionInto(shm.hdr, 48000U, s2);
        NUDDC_EXPECT_EQ(s2.samplePosition, 1000ULL);
    }
}

NUDDC_TEST(V128_A2_WriteInterleavedToRingUncheckedAllModesAndWrapBoundaries) {
    constexpr uint32_t kCap       = 128U;
    constexpr size_t   kGuard     = 16U; /* 8 stereo frames (64B) each side */
    constexpr size_t   kRingWords = static_cast<size_t>(kCap) * 2U;
    constexpr size_t   kTotalWords = kRingWords + kGuard * 2U;

    std::vector<int32_t> srcL(kCap + 8U, 0);
    std::vector<int32_t> srcR(kCap + 8U, 0);
    for (uint32_t i = 0U; i < kCap + 8U; ++i) {
        srcL[i] = SampleL(i + 500U);
        srcR[i] = SampleR(i + 500U);
    }

    auto* ringMem = static_cast<int32_t*>(_aligned_malloc(kTotalWords * sizeof(int32_t), 64U));
    NUDDC_ASSERT_TRUE(ringMem != nullptr);
    int32_t* const ring = ringMem + kGuard; /* 64B-aligned ring base */

    struct ModeCase {
        uint32_t           abiMode;
        StereoInterleaveFn fn;
    };
    std::vector<ModeCase> modes = {
        { NUDDC_SIMD_NOSIMD,    ResolvePcmS32InterleaverForMode(NUDDC_SIMD_NOSIMD) },
        { NUDDC_SIMD_NOSIMD_NT, ResolvePcmS32InterleaverForMode(NUDDC_SIMD_NOSIMD_NT) },
        { NUDDC_SIMD_SSE2,      ResolvePcmS32InterleaverForMode(NUDDC_SIMD_SSE2) },
        { NUDDC_SIMD_SSE2_NT,   ResolvePcmS32InterleaverForMode(NUDDC_SIMD_SSE2_NT) },
        { NUDDC_SIMD_AVX2,      ResolvePcmS32InterleaverForMode(NUDDC_SIMD_AVX2) },
    };
    if (GetMaxSupportedSimdLevel() == SimdLevel::Avx2) {
        modes.push_back({ NUDDC_SIMD_AVX2, &InterleavePcmS32_Avx2 });
    }

    struct WriteCase {
        uint64_t writeIdx;
        uint32_t frameCount;
    };
    const WriteCase cases[] = {
        /* Non-wrap straight paths (even/odd frame starts, tails, full ring, 64-bit wrap index) */
        { 0ULL,                      1U },
        { 0ULL,                      3U },
        { 0ULL,                      8U },
        { 0ULL,                     17U },
        { 0ULL,                    128U },
        { 1ULL,                      1U },
        { 1ULL,                      5U },
        { 1ULL,                     16U },
        { 1ULL,                     33U },
        { 1ULL,                    127U },
        { 65536ULL + 3ULL,          29U },
        /* Wrap boundaries (WriteInterleavedToRingWrappedWarm): 1/2/3/15 frames before end + >4G index */
        { 127ULL,                    2U },
        { 127ULL,                    5U },
        { 127ULL,                   17U },
        { 127ULL,                  128U },
        { 126ULL,                    3U },
        { 126ULL,                    9U },
        { 126ULL,                   19U },
        { 126ULL,                  128U },
        { 125ULL,                    4U },
        { 125ULL,                   11U },
        { 125ULL,                   20U },
        { 125ULL,                  128U },
        { 113ULL,                   16U },
        { 113ULL,                   32U },
        { 113ULL,                   65U },
        { (1ULL << 33) + 123ULL,    19U },
    };

    for (const ModeCase& mc : modes) {
        NUDDC_ASSERT_TRUE(mc.fn != nullptr);
        for (const WriteCase& wc : cases) {
            for (int chMode = 0; chMode < 4; ++chMode) {
                const int32_t* ch0 = (chMode == 0 || chMode == 1) ? srcL.data() : nullptr;
                const int32_t* ch1 = (chMode == 0 || chMode == 2) ? srcR.data() : nullptr;

                for (size_t k = 0U; k < kTotalWords; ++k) {
                    ringMem[k] = kCanary;
                }

                WriteInterleavedToRingUnchecked(mc.fn, ring, kCap, wc.writeIdx, ch0, ch1, wc.frameCount);

                std::vector<int32_t> refRing(kRingWords, kCanary);
                for (uint32_t i = 0U; i < wc.frameCount; ++i) {
                    const uint32_t pos = static_cast<uint32_t>((wc.writeIdx + i) & (kCap - 1U));
                    refRing[static_cast<size_t>(pos) * 2U]      = (ch0 != nullptr) ? ch0[i] : 0;
                    refRing[static_cast<size_t>(pos) * 2U + 1U] = (ch1 != nullptr) ? ch1[i] : 0;
                }

                NUDDC_EXPECT_EQ(std::memcmp(ring, refRing.data(), kRingWords * sizeof(int32_t)), 0);
                for (size_t g = 0U; g < kGuard; ++g) {
                    NUDDC_EXPECT_EQ(ringMem[g], kCanary);
                    NUDDC_EXPECT_EQ(ringMem[kGuard + kRingWords + g], kCanary);
                }
            }
        }
    }

    _aligned_free(ringMem);

    /* Startup invariant validation in MmcssAudioThread::Start() for unchecked ring path */
    {
        TestShm shm;
        NUDDC_ASSERT_TRUE(shm.raw != nullptr);
        HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        NUDDC_ASSERT_TRUE(hNotify != nullptr);
        int32_t chBuf[64]{};

        MmcssThreadConfig cfg{};
        cfg.shmHeader            = shm.hdr;
        cfg.ringBase             = shm.ring;
        cfg.hNotifyEvent         = hNotify;
        cfg.interleaveFn         = &NuddcInterleavePcmS32Sse2Nt;
        cfg.channelBuffers[0][0] = chBuf;
        cfg.channelBuffers[0][1] = chBuf;
        cfg.channelBuffers[1][0] = chBuf;
        cfg.channelBuffers[1][1] = chBuf;
        cfg.sampleRateHz         = 48000U;
        cfg.initialUrbMs         = 8U;
        cfg.callbacks.bufferSwitch = [](ASIOInt32, ASIOBool) {};

        MmcssAudioThread worker;
        /* Non-power-of-two ringCapacityFrames must be rejected */
        cfg.ringCapacityFrames = 100U;
        cfg.asioBufferFrames   = 64U;
        NUDDC_EXPECT_FALSE(worker.Start(cfg));

        cfg.ringCapacityFrames = 48000U;
        cfg.asioBufferFrames   = 256U;
        NUDDC_EXPECT_FALSE(worker.Start(cfg));

        /* asioBufferFrames > ringCapacityFrames must be rejected */
        cfg.ringCapacityFrames = 1024U;
        cfg.asioBufferFrames   = 2048U;
        NUDDC_EXPECT_FALSE(worker.Start(cfg));

        /* Zero capacity / zero block size must be rejected */
        cfg.ringCapacityFrames = 0U;
        cfg.asioBufferFrames   = 64U;
        NUDDC_EXPECT_FALSE(worker.Start(cfg));

        cfg.ringCapacityFrames = 1024U;
        cfg.asioBufferFrames   = 0U;
        NUDDC_EXPECT_FALSE(worker.Start(cfg));

        CloseHandle(hNotify);
    }
}

NUDDC_TEST(V128_A2_A3_FallbackQueueMatrixAndPodCtorSafety) {
    /* 1. Complete ClampAsioQueueCountForRate matrix across <=192k, 352.8/384k (8ms vs 4ms), >=705.6k */
    for (uint32_t lowRate : { 44100U, 48000U, 88200U, 96000U, 176400U, 192000U }) {
        for (uint32_t urbMs : { 0U, 1U, 4U, 8U, 16U }) {
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(0U, lowRate, urbMs), 3U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(1U, lowRate, urbMs), 3U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(2U, lowRate, urbMs), 2U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(3U, lowRate, urbMs), 3U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(4U, lowRate, urbMs), 4U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(5U, lowRate, urbMs), 5U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(6U, lowRate, urbMs), 6U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(7U, lowRate, urbMs), 3U);
        }
    }

    for (uint32_t midHighRate : { 352800U, 384000U }) {
        /* 8 ms+ -> clamped to Q3 */
        for (uint32_t urbMs : { 8U, 16U }) {
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(2U, midHighRate, urbMs), 2U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(3U, midHighRate, urbMs), 3U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(4U, midHighRate, urbMs), 3U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(5U, midHighRate, urbMs), 3U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(6U, midHighRate, urbMs), 3U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(0U, midHighRate, urbMs), 3U);
        }
        /* < 8 ms (including 4 ms & default 0) -> clamped to Q4 */
        for (uint32_t urbMs : { 0U, 1U, 2U, 4U }) {
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(2U, midHighRate, urbMs), 2U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(3U, midHighRate, urbMs), 3U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(4U, midHighRate, urbMs), 4U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(5U, midHighRate, urbMs), 4U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(6U, midHighRate, urbMs), 4U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(9U, midHighRate, urbMs), 3U);
        }
    }

    for (uint32_t ultraRate : { 705600U, 768000U }) {
        for (uint32_t urbMs : { 0U, 1U, 4U, 8U }) {
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(2U, ultraRate, urbMs), 2U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(3U, ultraRate, urbMs), 3U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(4U, ultraRate, urbMs), 4U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(5U, ultraRate, urbMs), 4U);
            NUDDC_EXPECT_EQ(ClampAsioQueueCountForRate(6U, ultraRate, urbMs), 4U);
        }
    }

    /* 2. Safe POD-only ZeroBytesNoSimd constructor initialization checks */
    {
        PersistentVaBuffer vaBuf;
        NUDDC_EXPECT_TRUE(vaBuf.Data() == nullptr);
        NUDDC_EXPECT_EQ(vaBuf.ActiveBytes(), static_cast<size_t>(0U));
        NUDDC_EXPECT_EQ(vaBuf.CommittedBytes(), static_cast<size_t>(0U));
        NUDDC_EXPECT_EQ(vaBuf.ReservedBytes(), static_cast<size_t>(0U));
        NUDDC_EXPECT_FALSE(vaBuf.IsLocked());

        PersistentObjectAndCodePin pins;
        NUDDC_EXPECT_FALSE(pins.IsObjectLocked());
        NUDDC_EXPECT_FALSE(pins.IsCodePinned());

        MmcssAudioThread worker;
        NUDDC_EXPECT_FALSE(worker.IsRunning());
        NUDDC_EXPECT_FALSE(worker.IsOnWorkerThread());
        NUDDC_EXPECT_FALSE(worker.HasThreadHandle());
        NUDDC_EXPECT_FALSE(worker.HasActiveWorkerId());
        NUDDC_EXPECT_FALSE(worker.IsUsingNoMmcss());

        constexpr auto off = MmcssAudioThread::GetCacheLineOffsets();
        NUDDC_EXPECT_EQ(off.running % 64U, static_cast<size_t>(0U));
        NUDDC_EXPECT_NE(off.running / 64U, off.inBufferSwitch / 64U);
        NUDDC_EXPECT_NE(off.running / 64U, off.lastReportedSamplePos / 64U);
    }

    /* 3. 0xAA-poisoned aligned placement-new POD constructor verification */
    {
        /* PersistentVaBuffer: all 5 POD fields zeroed from 0xAA storage */
        alignas(PersistentVaBuffer) uint8_t rawVa[sizeof(PersistentVaBuffer)];
        std::memset(rawVa, 0xAA, sizeof(rawVa));
        auto* pVa = new (rawVa) PersistentVaBuffer();
        NUDDC_EXPECT_TRUE(pVa->Data() == nullptr);
        NUDDC_EXPECT_EQ(pVa->ActiveBytes(), static_cast<size_t>(0U));
        NUDDC_EXPECT_EQ(pVa->CommittedBytes(), static_cast<size_t>(0U));
        NUDDC_EXPECT_EQ(pVa->ReservedBytes(), static_cast<size_t>(0U));
        NUDDC_EXPECT_FALSE(pVa->IsLocked());
        pVa->ZeroActive();
        pVa->ReleaseActiveKeepVa();
        NUDDC_EXPECT_TRUE(pVa->Acquire(4096U));
        NUDDC_EXPECT_TRUE(pVa->Data() != nullptr);
        NUDDC_EXPECT_EQ(pVa->ActiveBytes(), static_cast<size_t>(4096U));
        pVa->~PersistentVaBuffer();

        /* PersistentObjectAndCodePin: default ctor & custom RefcountedCodePin& ctor from 0xAA storage */
        alignas(PersistentObjectAndCodePin) uint8_t rawPinDef[sizeof(PersistentObjectAndCodePin)];
        std::memset(rawPinDef, 0xAA, sizeof(rawPinDef));
        auto* pPinDef = new (rawPinDef) PersistentObjectAndCodePin();
        NUDDC_EXPECT_FALSE(pPinDef->IsObjectLocked());
        NUDDC_EXPECT_FALSE(pPinDef->IsCodePinned());
        pPinDef->Release();
        pPinDef->~PersistentObjectAndCodePin();

        RefcountedCodePin localCodePin;
        NUDDC_EXPECT_EQ(localCodePin.GetRefCount(), 0U);
        HMODULE hSelf = GetModuleHandleW(nullptr);
        NUDDC_ASSERT_TRUE(hSelf != nullptr);

        alignas(PersistentObjectAndCodePin) uint8_t rawPinCustom[sizeof(PersistentObjectAndCodePin)];
        std::memset(rawPinCustom, 0xAA, sizeof(rawPinCustom));
        auto* pPinCustom = new (rawPinCustom) PersistentObjectAndCodePin(localCodePin);
        NUDDC_EXPECT_FALSE(pPinCustom->IsObjectLocked());
        NUDDC_EXPECT_FALSE(pPinCustom->IsCodePinned());
        pPinCustom->Acquire(nullptr, 0U, hSelf);
        NUDDC_EXPECT_FALSE(pPinCustom->IsObjectLocked());
        NUDDC_EXPECT_TRUE(pPinCustom->IsCodePinned());
        NUDDC_EXPECT_EQ(localCodePin.GetRefCount(), 1U);
        pPinCustom->~PersistentObjectAndCodePin();
        NUDDC_EXPECT_EQ(localCodePin.GetRefCount(), 0U);

        /* MmcssAudioThread: POD prefix zeroed + non-zero sentinels restored + all 5 atomics intact */
        alignas(MmcssAudioThread) uint8_t rawWorker[sizeof(MmcssAudioThread)];
        std::memset(rawWorker, 0xAA, sizeof(rawWorker));
        auto* pWorker = new (rawWorker) MmcssAudioThread();

        NUDDC_EXPECT_FALSE(pWorker->IsRunning());
        NUDDC_EXPECT_FALSE(pWorker->IsOnWorkerThread());
        NUDDC_EXPECT_FALSE(pWorker->HasThreadHandle());
        NUDDC_EXPECT_FALSE(pWorker->HasActiveWorkerId());
        NUDDC_EXPECT_FALSE(pWorker->IsUsingNoMmcss());

        /* Verify exact non-zero POD sentinels & zeroed flags in PodState layout */
        constexpr auto off = MmcssAudioThread::GetCacheLineOffsets();
        NUDDC_EXPECT_EQ(off.cfg, static_cast<size_t>(0U));
        NUDDC_EXPECT_EQ(off.inBufferSwitch % 64U, static_cast<size_t>(0U));
        NUDDC_EXPECT_EQ(off.liveTuning % 64U, static_cast<size_t>(0U));
        NUDDC_EXPECT_EQ(off.running % 64U, static_cast<size_t>(0U));
        NUDDC_EXPECT_EQ(off.lastReportedSamplePos % 64U, static_cast<size_t>(0U));
        NUDDC_EXPECT_NE(off.running / 64U, off.inBufferSwitch / 64U);
        NUDDC_EXPECT_NE(off.running / 64U, off.lastReportedSamplePos / 64U);

        const auto* workerBytes = reinterpret_cast<const uint8_t*>(pWorker);
        bool     inSwitchVal       = true;
        bool     blockCommittedVal = false;
        uint32_t activeSimdVal     = 0U;
        uint32_t prePinnedVal      = 0U;
        constexpr size_t kAvrtOff =
            (off.asioTime + sizeof(ASIOTime) + alignof(HANDLE) - 1U) & ~(alignof(HANDLE) - 1U);
        constexpr size_t kPrePinnedOff = kAvrtOff + sizeof(HANDLE);
        static_assert(kPrePinnedOff + sizeof(uint32_t) <= off.running,
                      "prePinnedCpu must lie strictly before m_running");
        std::memcpy(&inSwitchVal,       workerBytes + off.inBufferSwitch, sizeof(inSwitchVal));
        std::memcpy(&blockCommittedVal, workerBytes + off.inBufferSwitch + sizeof(bool), sizeof(blockCommittedVal));
        std::memcpy(&activeSimdVal,     workerBytes + off.blocksDone + sizeof(uint64_t), sizeof(activeSimdVal));
        std::memcpy(&prePinnedVal,      workerBytes + kPrePinnedOff, sizeof(prePinnedVal));

        NUDDC_EXPECT_FALSE(inSwitchVal);
        NUDDC_EXPECT_TRUE(blockCommittedVal);
        NUDDC_EXPECT_EQ(activeSimdVal, static_cast<uint32_t>(NUDDC_SIMD_SSE2_NT));
        NUDDC_EXPECT_EQ(prePinnedVal, static_cast<uint32_t>(NUDDC_CPU_UNCHANGED));

        /* Verify m_lastReportedSamplePos == 0 and m_cachedQpcFreqHz == 0 (not 0xAA) */
        TestShm shm;
        NUDDC_ASSERT_TRUE(shm.raw != nullptr);
        shm.hdr->Meta.QpcFrequencyHz = 10000000ULL;
        ShmStoreRelease32(&shm.hdr->Consumer.TimingSeq, 2U);
        ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 123ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, 0ULL);
        const TimingSnapshot snap = pWorker->ReadInterpolatedPosition(shm.hdr, 48000U);
        NUDDC_EXPECT_EQ(snap.samplePosition, 123ULL);
        NUDDC_EXPECT_LT(0ULL, snap.systemTimeNs);

        /* Safe no-op calls on poisoned-constructed worker (m_pod.cfg / m_pod.hThread == nullptr) */
        pWorker->OnHostOutputReady();
        pWorker->RequestAsyncStop();
        pWorker->Stop();
        pWorker->~MmcssAudioThread();
    }
}

NUDDC_TEST(A4_ReopenOrFallbackReenumerateRecoveryAndZeroLeak) {
    const HANDLE kFakeHandle1 = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x1010U));
    const HANDLE kFakeHandle2 = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x2020U));

    /* 1. Fast path: OpenDeviceHandle succeeds -> NEVER re-enumerates or queries caps */
    {
        int openCalls = 0;
        int reenumCalls = 0;
        const bool ok = ReopenOrFallbackReenumerate(
            [&]() noexcept { ++openCalls; return true; },
            [&]() noexcept { ++reenumCalls; return false; });
        NUDDC_EXPECT_TRUE(ok);
        NUDDC_EXPECT_EQ(openCalls, 1);
        NUDDC_EXPECT_EQ(reenumCalls, 0);
    }

    /* 2. Port replug / driver restart: stale path fails -> QueryDosDeviceW pre-open + QueryCaps succeeds */
    {
        HANDLE activeHandle = INVALID_HANDLE_VALUE;
        bool pathCleared = false;
        int resetCalls = 0;
        int openCalls = 0;
        int capsCalls = 0;
        DWORD capturedErr = ERROR_SUCCESS;

        const bool ok = ReopenOrFallbackReenumerate(
            [&]() noexcept { return false; },
            [&]() noexcept {
                return EnumerateOpenAndQueryCapsCore(
                    [&](HANDLE& hOut, DWORD& errOut) noexcept {
                        hOut = kFakeHandle1;
                        errOut = ERROR_SUCCESS;
                        return true;
                    },
                    [&]() noexcept { ++openCalls; return false; },
                    [&](HANDLE hNew, bool clearPath) noexcept {
                        ++resetCalls;
                        activeHandle = hNew;
                        pathCleared = clearPath;
                    },
                    [&]() noexcept { ++capsCalls; return activeHandle == kFakeHandle1; },
                    [&](DWORD err) noexcept { capturedErr = err; });
            });
        NUDDC_EXPECT_TRUE(ok);
        NUDDC_EXPECT_EQ(activeHandle, kFakeHandle1);
        NUDDC_EXPECT_FALSE(pathCleared);
        NUDDC_EXPECT_EQ(resetCalls, 1);
        NUDDC_EXPECT_EQ(openCalls, 0);
        NUDDC_EXPECT_EQ(capsCalls, 1);
        NUDDC_EXPECT_EQ(capturedErr, static_cast<DWORD>(ERROR_SUCCESS));
    }

    /* 3. QueryCaps failure MUST call ResetDeviceHandleExclusive(INVALID_HANDLE_VALUE, true) -> 0 handle leak */
    {
        HANDLE activeHandle = INVALID_HANDLE_VALUE;
        bool pathCleared = false;
        int resetCalls = 0;
        bool sawValidHandleDuringCaps = false;

        const bool ok = EnumerateOpenAndQueryCapsCore(
            [&](HANDLE& hOut, DWORD& errOut) noexcept {
                hOut = kFakeHandle2;
                errOut = ERROR_SUCCESS;
                return true;
            },
            [&]() noexcept { return false; },
            [&](HANDLE hNew, bool clearPath) noexcept {
                ++resetCalls;
                activeHandle = hNew;
                pathCleared = clearPath;
            },
            [&]() noexcept {
                sawValidHandleDuringCaps = (activeHandle == kFakeHandle2);
                return false;
            },
            [&](DWORD) noexcept {});
        NUDDC_EXPECT_FALSE(ok);
        NUDDC_EXPECT_TRUE(sawValidHandleDuringCaps);
        NUDDC_EXPECT_EQ(activeHandle, INVALID_HANDLE_VALUE);
        NUDDC_EXPECT_TRUE(pathCleared);
        NUDDC_EXPECT_EQ(resetCalls, 2);
    }

    /* 4. cfgmgr32 fallback path (hOpened == INVALID_HANDLE_VALUE && openErr == ERROR_SUCCESS) -> OpenDeviceHandle + QueryCaps */
    {
        HANDLE activeHandle = INVALID_HANDLE_VALUE;
        bool pathCleared = false;
        int openCalls = 0;
        int capsCalls = 0;

        const bool ok = EnumerateOpenAndQueryCapsCore(
            [&](HANDLE& hOut, DWORD& errOut) noexcept {
                hOut = INVALID_HANDLE_VALUE;
                errOut = ERROR_SUCCESS;
                return true;
            },
            [&]() noexcept {
                ++openCalls;
                activeHandle = kFakeHandle1;
                return true;
            },
            [&](HANDLE hNew, bool clearPath) noexcept {
                activeHandle = hNew;
                pathCleared = clearPath;
            },
            [&]() noexcept { ++capsCalls; return activeHandle == kFakeHandle1; },
            [&](DWORD) noexcept {});
        NUDDC_EXPECT_TRUE(ok);
        NUDDC_EXPECT_EQ(openCalls, 1);
        NUDDC_EXPECT_EQ(capsCalls, 1);
        NUDDC_EXPECT_EQ(activeHandle, kFakeHandle1);
        NUDDC_EXPECT_FALSE(pathCleared);
    }

    /* 5. Pre-open CreateFileW failure (openErr != ERROR_SUCCESS) -> reports error, clears handle+path */
    {
        HANDLE activeHandle = kFakeHandle1;
        bool pathCleared = false;
        DWORD capturedErr = ERROR_SUCCESS;
        int capsCalls = 0;

        const bool ok = EnumerateOpenAndQueryCapsCore(
            [&](HANDLE& hOut, DWORD& errOut) noexcept {
                hOut = INVALID_HANDLE_VALUE;
                errOut = ERROR_ACCESS_DENIED;
                return true;
            },
            [&]() noexcept { return true; },
            [&](HANDLE hNew, bool clearPath) noexcept {
                activeHandle = hNew;
                pathCleared = clearPath;
            },
            [&]() noexcept { ++capsCalls; return true; },
            [&](DWORD err) noexcept { capturedErr = err; });
        NUDDC_EXPECT_FALSE(ok);
        NUDDC_EXPECT_EQ(capturedErr, static_cast<DWORD>(ERROR_ACCESS_DENIED));
        NUDDC_EXPECT_EQ(activeHandle, INVALID_HANDLE_VALUE);
        NUDDC_EXPECT_TRUE(pathCleared);
        NUDDC_EXPECT_EQ(capsCalls, 0);
    }

    /* 6. Unplug (EnumerateDevicePath fails) -> fails fast, clears handle+path, 0 QueryCaps */
    {
        HANDLE activeHandle = kFakeHandle1;
        bool pathCleared = false;
        int capsCalls = 0;

        const bool ok = EnumerateOpenAndQueryCapsCore(
            [&](HANDLE& hOut, DWORD& errOut) noexcept {
                hOut = INVALID_HANDLE_VALUE;
                errOut = ERROR_SUCCESS;
                return false;
            },
            [&]() noexcept { return true; },
            [&](HANDLE hNew, bool clearPath) noexcept {
                activeHandle = hNew;
                pathCleared = clearPath;
            },
            [&]() noexcept { ++capsCalls; return true; },
            [&](DWORD) noexcept {});
        NUDDC_EXPECT_FALSE(ok);
        NUDDC_EXPECT_EQ(activeHandle, INVALID_HANDLE_VALUE);
        NUDDC_EXPECT_TRUE(pathCleared);
        NUDDC_EXPECT_EQ(capsCalls, 0);
    }

    /* 7. cfgmgr32 fallback where OpenDeviceHandle fails -> clears handle+path, 0 QueryCaps */
    {
        HANDLE activeHandle = kFakeHandle1;
        bool pathCleared = false;
        int openCalls = 0;
        int capsCalls = 0;

        const bool ok = EnumerateOpenAndQueryCapsCore(
            [&](HANDLE& hOut, DWORD& errOut) noexcept {
                hOut = INVALID_HANDLE_VALUE;
                errOut = ERROR_SUCCESS;
                return true;
            },
            [&]() noexcept { ++openCalls; return false; },
            [&](HANDLE hNew, bool clearPath) noexcept {
                activeHandle = hNew;
                pathCleared = clearPath;
            },
            [&]() noexcept { ++capsCalls; return true; },
            [&](DWORD) noexcept {});
        NUDDC_EXPECT_FALSE(ok);
        NUDDC_EXPECT_EQ(openCalls, 1);
        NUDDC_EXPECT_EQ(activeHandle, INVALID_HANDLE_VALUE);
        NUDDC_EXPECT_TRUE(pathCleared);
        NUDDC_EXPECT_EQ(capsCalls, 0);
    }
}

NUDDC_TEST(A_R4_1_ControlPanelWorkDirPreservesDriveRoot) {
    wchar_t dir[64]{};

    /* Drive root MUST keep trailing '\' ("C:\" instead of relative "C:") */
    ExtractControlPanelWorkDir(L"C:\\NuddcPanel.exe", dir, 64U);
    NUDDC_EXPECT_EQ(std::wcscmp(dir, L"C:\\"), 0);

    ExtractControlPanelWorkDir(L"D:\\NuddcPanel.exe", dir, 64U);
    NUDDC_EXPECT_EQ(std::wcscmp(dir, L"D:\\"), 0);

    /* Extended-length drive root MUST also keep trailing '\' ("\\?\C:\") */
    ExtractControlPanelWorkDir(L"\\\\?\\C:\\NuddcPanel.exe", dir, 64U);
    NUDDC_EXPECT_EQ(std::wcscmp(dir, L"\\\\?\\C:\\"), 0);

    ExtractControlPanelWorkDir(L"\\\\?\\D:\\NuddcPanel.exe", dir, 64U);
    NUDDC_EXPECT_EQ(std::wcscmp(dir, L"\\\\?\\D:\\"), 0);

    ExtractControlPanelWorkDir(L"\\\\?\\C:\\Program Files\\NuddcPanel.exe", dir, 64U);
    NUDDC_EXPECT_EQ(std::wcscmp(dir, L"\\\\?\\C:\\Program Files"), 0);

    ExtractControlPanelWorkDir(L"\\\\?\\C:\\NuddcPanel.exe", dir, 7U); /* needs 8 chars incl. NUL */
    NUDDC_EXPECT_EQ(dir[0], L'\0');

    /* Nested directory strips filename and trailing slash cleanly */
    ExtractControlPanelWorkDir(L"C:\\Program Files\\NUDDC_Unofficial\\NuddcPanel.exe", dir, 64U);
    NUDDC_EXPECT_EQ(std::wcscmp(dir, L"C:\\Program Files\\NUDDC_Unofficial"), 0);

    /* Relative / no-slash / null / insufficient capacity fail safely to empty string */
    ExtractControlPanelWorkDir(L"NuddcPanel.exe", dir, 64U);
    NUDDC_EXPECT_EQ(dir[0], L'\0');

    ExtractControlPanelWorkDir(L"C:\\NuddcPanel.exe", dir, 3U); /* needs 4 chars incl. NUL */
    NUDDC_EXPECT_EQ(dir[0], L'\0');

    ExtractControlPanelWorkDir(nullptr, dir, 64U);
    NUDDC_EXPECT_EQ(dir[0], L'\0');

    ExtractControlPanelWorkDir(L"C:\\NuddcPanel.exe", nullptr, 0U);
}

NUDDC_TEST(A_R4_2_GetLatenciesAndInternalBufferSamplesAlignment) {
    constexpr uint32_t kLockDelay = 8U;

    /* 1. 44.1 kHz / 1 ms / Q2 / 1x / 256f (Low-Latency):
     *    wm.targetFill=512 -> ringLatency=256 (1 block), extraRing=0, usbFrames=88, lock=8
     *    outputLatency=352 (~7.98 ms, -256f vs old 608), internalBuffer=96 (usb+lock) */
    {
        const AsioOutputLatencyInfo lat = ComputeAsioOutputLatencyInfo(
            256U, 1U, 44100U, NUDDC_RING_CAPACITY_FRAMES, 2U, 1U, kLockDelay);
        NUDDC_EXPECT_EQ(lat.outputLatencyFrames, 256U + 88U + kLockDelay);
        NUDDC_EXPECT_EQ(lat.internalBufferFrames, 0U + 88U + kLockDelay);
        NUDDC_EXPECT_EQ(lat.outputLatencyFrames - lat.internalBufferFrames, 256U);
    }

    /* 2. 44.1 kHz / 16 ms / Q3 / 1x / 1024f (Auto):
     *    wm.targetFill=3160 -> ringLatency=2136, extraRing=1112, usbFrames=2116, lock=8
     *    outputLatency=4260 (~96.60 ms, -1024f vs old 5284), internalBuffer=3236 */
    {
        const AsioOutputLatencyInfo lat = ComputeAsioOutputLatencyInfo(
            1024U, 16U, 44100U, NUDDC_RING_CAPACITY_FRAMES, 3U, 1U, kLockDelay);
        NUDDC_EXPECT_EQ(lat.outputLatencyFrames, 2136U + 2116U + kLockDelay);
        NUDDC_EXPECT_EQ(lat.internalBufferFrames, 1112U + 2116U + kLockDelay);
        NUDDC_EXPECT_EQ(lat.outputLatencyFrames - lat.internalBufferFrames, 1024U);
    }

    /* 3. 44.1 kHz / 16 ms / Q3 / 1x / 3528f (Harmonic):
     *    wm.targetFill=7056 -> ringLatency=3528 (1 block), extraRing=0, usbFrames=2116, lock=8
     *    outputLatency=5652 (~128.16 ms, -3528f vs old 9180), internalBuffer=2124 */
    {
        const AsioOutputLatencyInfo lat = ComputeAsioOutputLatencyInfo(
            3528U, 16U, 44100U, NUDDC_RING_CAPACITY_FRAMES, 3U, 1U, kLockDelay);
        NUDDC_EXPECT_EQ(lat.outputLatencyFrames, 3528U + 2116U + kLockDelay);
        NUDDC_EXPECT_EQ(lat.internalBufferFrames, 0U + 2116U + kLockDelay);
        NUDDC_EXPECT_EQ(lat.outputLatencyFrames - lat.internalBufferFrames, 3528U);
    }

    /* 4. 44.1 kHz / 16 ms / Q3 / 2x batch / 1024f:
     *    wm.targetFill=4184 -> ringLatency=3160, extraRing=2136, usbFrames=2116, lock=8 */
    {
        const AsioOutputLatencyInfo lat = ComputeAsioOutputLatencyInfo(
            1024U, 16U, 44100U, NUDDC_RING_CAPACITY_FRAMES, 3U, 2U, kLockDelay);
        NUDDC_EXPECT_EQ(lat.outputLatencyFrames, 3160U + 2116U + kLockDelay);
        NUDDC_EXPECT_EQ(lat.internalBufferFrames, 2136U + 2116U + kLockDelay);
        NUDDC_EXPECT_EQ(lat.outputLatencyFrames - lat.internalBufferFrames, 1024U);
    }

    /* 5. High-rate 384 kHz / 8 ms / Q3 / 1x / 4096f & full invariant sweep */
    {
        const uint32_t rates[]   = { 44100U, 48000U, 96000U, 192000U, 352800U, 384000U };
        const uint32_t buffers[] = { 256U, 1024U, 3528U, 4096U };
        const uint32_t batches[] = { 1U, 2U, 4U };
        for (uint32_t rate : rates) {
            const uint32_t urbMs = (rate >= 352800U) ? 8U : 16U;
            for (uint32_t buf : buffers) {
                for (uint32_t batch : batches) {
                    const RingWatermarks wm = ComputeRingWatermarks(
                        buf, urbMs, rate, NUDDC_RING_CAPACITY_FRAMES, 3U, batch);
                    const AsioOutputLatencyInfo lat = ComputeAsioOutputLatencyInfo(
                        buf, urbMs, rate, NUDDC_RING_CAPACITY_FRAMES, 3U, batch, kLockDelay);
                    const uint32_t usbFrames = ComputeUsbQueueFramesForTuning(rate, urbMs, 3U);
                    const uint32_t expectedRing = (wm.targetFill > buf) ? (wm.targetFill - buf) : 0U;
                    NUDDC_EXPECT_EQ(lat.outputLatencyFrames, expectedRing + usbFrames + kLockDelay);
                    NUDDC_EXPECT_LE(lat.internalBufferFrames, lat.outputLatencyFrames);
                    if (expectedRing >= buf) {
                        NUDDC_EXPECT_EQ(lat.outputLatencyFrames - lat.internalBufferFrames, buf);
                    }
                }
            }
        }
    }

    /* 6. Edge case: tiny ring capacity / zero bufFrames must never underflow */
    {
        const AsioOutputLatencyInfo tiny = ComputeAsioOutputLatencyInfo(256U, 1U, 44100U, 128U, 2U, 1U, 0U);
        NUDDC_EXPECT_EQ(tiny.outputLatencyFrames, 88U);
        NUDDC_EXPECT_EQ(tiny.internalBufferFrames, 88U);

        const AsioOutputLatencyInfo zeroBuf = ComputeAsioOutputLatencyInfo(0U, 8U, 48000U, 65536U, 3U, 1U, 8U);
        NUDDC_EXPECT_EQ(zeroBuf.outputLatencyFrames, ComputeUsbQueueFramesForTuning(48000U, 8U, 3U) + 8U);
        NUDDC_EXPECT_EQ(zeroBuf.internalBufferFrames, zeroBuf.outputLatencyFrames);
    }
}

namespace {

uint64_t UnpackAsioSamplesU64(const ASIOSamples& s) noexcept {
#if NATIVE_INT64
    return static_cast<uint64_t>(s);
#else
    return (static_cast<uint64_t>(s.hi) << 32) | static_cast<uint64_t>(s.lo);
#endif
}

struct R5A1StopPositionHarness {
    CRITICAL_SECTION      lifecycleLock{};
    SRWLOCK               shmLock = SRWLOCK_INIT;
    MmcssAudioThread      worker;
    NUDDC_SHM_HEADER*     shmHeader = nullptr;
    std::atomic<uint32_t> sampleRateHz{48000U};
    std::atomic<bool>     initialized{true};
    std::atomic<bool>     running{false};
    std::atomic<bool>     stoppingWorker{false};
    std::atomic<uint64_t> resetGen{0ULL};
    HANDLE                hNotify               = nullptr;
    HANDLE                hInCallback           = nullptr;
    HANDLE                hInCallbackVerified   = nullptr;
    HANDLE                hAllowCallbackExit    = nullptr;
    std::atomic<bool>     trapNextCallback{false};
    std::atomic<bool>     reentrantStopInTrap{false};
    std::atomic<uint64_t> minExpectedPos{0ULL};
    std::atomic<uint64_t> inCallbackObservedPos{0ULL};
    std::atomic<uint32_t> inCallbackPollsDuringStop{0U};
    std::atomic<bool>     inCallbackSawNotAdvancing{false};
    std::atomic<bool>     inCallbackSawUnexpectedRc{false};
    std::atomic<bool>     inCallbackSawBackwardOrZero{false};
    std::atomic<ASIOError> inCallbackReentrantRc{ASE_InvalidMode};

    R5A1StopPositionHarness() {
        InitializeCriticalSection(&lifecycleLock);
        InitializeSRWLock(&shmLock);
        hNotify             = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hInCallback         = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        hInCallbackVerified = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        hAllowCallbackExit  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    ~R5A1StopPositionHarness() {
        if (hAllowCallbackExit != nullptr) { SetEvent(hAllowCallbackExit); }
        (void)Stop();
        if (hAllowCallbackExit != nullptr)  { CloseHandle(hAllowCallbackExit); }
        if (hInCallbackVerified != nullptr) { CloseHandle(hInCallbackVerified); }
        if (hInCallback != nullptr)         { CloseHandle(hInCallback); }
        if (hNotify != nullptr)             { CloseHandle(hNotify); }
        DeleteCriticalSection(&lifecycleLock);
    }

    /* Mirrors NuddcAsioDriver::getSamplePosition() (`asio/nuddc_asio.cpp`). */
    ASIOError GetSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp) noexcept {
        if (!initialized.load(std::memory_order_acquire)) {
            return ASE_NotPresent;
        }
        if (sPos == nullptr || tStamp == nullptr) {
            return ASE_InvalidParameter;
        }

        AcquireSRWLockShared(&shmLock);
        if (running.load(std::memory_order_acquire) && shmHeader != nullptr) {
            const uint32_t streamState = ShmLoadAcquire32(&shmHeader->Consumer.StreamState);
            const bool streamAborted =
                (streamState != NUDDC_STATE_RUNNING || !worker.IsRunning());
            const uint32_t rateHz = sampleRateHz.load(std::memory_order_acquire);
            TimingSnapshot timing;
            worker.ReadInterpolatedPositionInto(shmHeader, rateHz, timing);
            ReleaseSRWLockShared(&shmLock);
            AssignAsioSamples(*sPos, timing.samplePosition);
            AssignAsioTimeStamp(*tStamp, timing.systemTimeNs);
            return streamAborted ? ASE_SPNotAdvancing : ASE_OK;
        }
        ReleaseSRWLockShared(&shmLock);

        AssignAsioSamples(*sPos, 0ULL);
        AssignAsioTimeStamp(*tStamp, 1ULL);
        return ASE_OK;
    }

    /* Mirrors NuddcAsioDriver::stop() (`asio/nuddc_asio.cpp`) with R5-A1 ordering. */
    ASIOError Stop() noexcept {
        const bool onWorkerThread = worker.IsOnWorkerThread();
        resetGen.fetch_add(1ULL, std::memory_order_acq_rel);

        if (onWorkerThread) {
            running.store(false, std::memory_order_release);
            worker.RequestAsyncStop();
            worker.ResetPositionTracking();

            bool gotLock = false;
            while (!stoppingWorker.load(std::memory_order_acquire)) {
                if (TryEnterCriticalSection(&lifecycleLock) != FALSE) {
                    gotLock = true;
                    break;
                }
                SwitchToThread();
            }
            if (!gotLock) {
                return ASE_OK;
            }
            if (!initialized.load(std::memory_order_acquire)) {
                LeaveCriticalSection(&lifecycleLock);
                return ASE_NotPresent;
            }
            running.store(false, std::memory_order_release);
            LeaveCriticalSection(&lifecycleLock);
            return ASE_OK;
        }

        EnterCriticalSection(&lifecycleLock);
        if (!initialized.load(std::memory_order_acquire)) {
            LeaveCriticalSection(&lifecycleLock);
            return ASE_NotPresent;
        }
        if (!running.load(std::memory_order_acquire) &&
            !worker.IsRunning() &&
            !worker.HasThreadHandle()) {
            LeaveCriticalSection(&lifecycleLock);
            return ASE_OK;
        }

        stoppingWorker.store(true, std::memory_order_release);
        worker.Stop();
        running.store(false, std::memory_order_release);
        stoppingWorker.store(false, std::memory_order_release);
        worker.ResetPositionTracking();

        LeaveCriticalSection(&lifecycleLock);
        return ASE_OK;
    }
};

R5A1StopPositionHarness* g_r5a1Harness = nullptr;

void MockR5A1BufferSwitch(ASIOInt32 /*doubleBufferIndex*/, ASIOBool /*directProcess*/) {
    R5A1StopPositionHarness* h = g_r5a1Harness;
    if (h == nullptr || !h->trapNextCallback.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    SetEvent(h->hInCallback);

    if (h->reentrantStopInTrap.load(std::memory_order_acquire)) {
        (void)WaitForSingleObject(h->hAllowCallbackExit, 3000U);
        const ASIOError rc = h->Stop();
        h->inCallbackReentrantRc.store(rc, std::memory_order_release);
        return;
    }

    /* Wait until external Stop() enters worker.Stop() and clears worker.m_running. */
    const uint64_t t0 = GetTickCount64();
    while (h->worker.IsRunning() && (GetTickCount64() - t0) < 3000ULL) {
        SwitchToThread();
    }

    uint64_t floorPos = h->minExpectedPos.load(std::memory_order_acquire);
    for (uint32_t i = 0U; i < 16U; ++i) {
        ASIOSamples sPos{};
        ASIOTimeStamp tStamp{};
        const ASIOError rc = h->GetSamplePosition(&sPos, &tStamp);
        const uint64_t pos = UnpackAsioSamplesU64(sPos);
        if (rc == ASE_SPNotAdvancing) {
            h->inCallbackSawNotAdvancing.store(true, std::memory_order_release);
        } else {
            h->inCallbackSawUnexpectedRc.store(true, std::memory_order_release);
        }
        if (pos == 0ULL || pos < floorPos) {
            h->inCallbackSawBackwardOrZero.store(true, std::memory_order_release);
        } else {
            floorPos = pos;
            h->inCallbackObservedPos.store(pos, std::memory_order_release);
        }
        h->inCallbackPollsDuringStop.fetch_add(1U, std::memory_order_acq_rel);
    }

    SetEvent(h->hInCallbackVerified);
    (void)WaitForSingleObject(h->hAllowCallbackExit, 3000U);
}

}  // namespace

NUDDC_TEST(R5_A1_GetSamplePositionMonotonicDuringStopWorkerJoin) {
    /*
     * R5-A1 regression:
     *   Verify that while external stop() is joining an active bufferSwitch() callback
     *   (m_workerThread.Stop() waiting on the worker thread), getSamplePosition() called
     *   from BOTH inside the active bufferSwitch() AND a concurrent external host meter
     *   thread stays strictly monotonic (>= N) and returns ASE_SPNotAdvancing instead of
     *   jumping backward N -> 0; returns (0, ASE_OK) only AFTER stop() has joined the
     *   worker; and preserves m_stoppingWorker re-entrant stop() non-deadlock.
     */
    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);
    constexpr uint32_t kBlock = 256U;
    std::vector<int32_t> b0L(kBlock, 0), b1L(kBlock, 0), b0R(kBlock, 0), b1R(kBlock, 0);

    R5A1StopPositionHarness harness;
    NUDDC_ASSERT_TRUE(harness.hNotify != nullptr);
    NUDDC_ASSERT_TRUE(harness.hInCallback != nullptr);
    NUDDC_ASSERT_TRUE(harness.hInCallbackVerified != nullptr);
    NUDDC_ASSERT_TRUE(harness.hAllowCallbackExit != nullptr);
    harness.shmHeader = shm.hdr;

    MmcssThreadConfig cfg{};
    cfg.shmHeader              = shm.hdr;
    cfg.ringBase               = shm.ring;
    cfg.ringCapacityFrames     = NUDDC_RING_CAPACITY_FRAMES;
    cfg.asioBufferFrames       = kBlock;
    cfg.sampleRateHz           = 48000U;
    cfg.initialUrbMs           = 4U;
    cfg.initialQueueCount      = 3U;
    cfg.hNotifyEvent           = harness.hNotify;
    cfg.interleaveFn           = &InterleavePcmS32_Sse2;
    cfg.channelBuffers[0][0]   = b0L.data();
    cfg.channelBuffers[0][1]   = b1L.data();
    cfg.channelBuffers[1][0]   = b0R.data();
    cfg.channelBuffers[1][1]   = b1R.data();
    cfg.callbacks.bufferSwitch = &MockR5A1BufferSwitch;
    g_r5a1Harness = &harness;

    auto wakeWorker = [&]() {
        const uint64_t w = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
        ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, w);
        ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, w);
        SetEvent(harness.hNotify);
    };

    /* Part 1: In-callback & concurrent external getSamplePosition() during stop() join */
    {
        constexpr uint64_t kInitialPresented = 96000ULL;
        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        ShmStoreRelease32(&shm.hdr->Consumer.StreamState, NUDDC_STATE_RUNNING);
        ShmStoreRelease32(&shm.hdr->Consumer.TimingSeq, 2U);
        ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, kInitialPresented);
        ShmStoreRelease64(&shm.hdr->Consumer.LastDpcQpcTicks, static_cast<uint64_t>(nowQpc.QuadPart));

        harness.worker.ResetPositionTracking();
        NUDDC_ASSERT_TRUE(harness.worker.Start(cfg));
        harness.running.store(true, std::memory_order_release);

        ASIOSamples sBefore{};
        ASIOTimeStamp tBefore{};
        NUDDC_EXPECT_EQ(harness.GetSamplePosition(&sBefore, &tBefore), ASE_OK);
        const uint64_t posBefore = UnpackAsioSamplesU64(sBefore);
        NUDDC_EXPECT_GE(posBefore, kInitialPresented);
        harness.minExpectedPos.store(posBefore, std::memory_order_release);

        ResetEvent(harness.hInCallback);
        ResetEvent(harness.hInCallbackVerified);
        ResetEvent(harness.hAllowCallbackExit);
        harness.reentrantStopInTrap.store(false, std::memory_order_release);
        harness.trapNextCallback.store(true, std::memory_order_release);

        const uint64_t tWake0 = GetTickCount64();
        DWORD waitCb = WAIT_TIMEOUT;
        while (waitCb != WAIT_OBJECT_0 && (GetTickCount64() - tWake0) < 3000ULL) {
            wakeWorker();
            waitCb = WaitForSingleObject(harness.hInCallback, 25U);
        }
        NUDDC_ASSERT_TRUE(waitCb == WAIT_OBJECT_0);

        std::atomic<ASIOError> stopRc{ASE_InvalidMode};
        std::thread stopThread([&]() {
            stopRc.store(harness.Stop(), std::memory_order_release);
        });

        /* Wait until stopThread is blocked inside worker.Stop() joining the active callback. */
        const uint64_t tStop0 = GetTickCount64();
        while ((harness.worker.IsRunning() || !harness.stoppingWorker.load(std::memory_order_acquire)) &&
               (GetTickCount64() - tStop0) < 3000ULL) {
            SwitchToThread();
        }
        NUDDC_EXPECT_FALSE(harness.worker.IsRunning());
        NUDDC_EXPECT_TRUE(harness.stoppingWorker.load(std::memory_order_acquire));
        NUDDC_EXPECT_TRUE(harness.running.load(std::memory_order_acquire));

        /* External host meter thread polls while stop() is actively joining bufferSwitch(). */
        uint64_t prevMeterPos = posBefore;
        for (uint32_t i = 0U; i < 32U; ++i) {
            ASIOSamples sMid{};
            ASIOTimeStamp tMid{};
            const ASIOError rcMid = harness.GetSamplePosition(&sMid, &tMid);
            const uint64_t posMid = UnpackAsioSamplesU64(sMid);
            NUDDC_EXPECT_EQ(rcMid, ASE_SPNotAdvancing);
            NUDDC_EXPECT_GE(posMid, prevMeterPos);
            NUDDC_EXPECT_NE(posMid, 0ULL);
            prevMeterPos = posMid;
        }

        const DWORD waitCbVerified = WaitForSingleObject(harness.hInCallbackVerified, 3000U);
        SetEvent(harness.hAllowCallbackExit);
        stopThread.join();

        NUDDC_EXPECT_EQ(waitCbVerified, static_cast<DWORD>(WAIT_OBJECT_0));
        NUDDC_EXPECT_EQ(stopRc.load(std::memory_order_acquire), ASE_OK);
        NUDDC_EXPECT_TRUE(harness.inCallbackSawNotAdvancing.load(std::memory_order_acquire));
        NUDDC_EXPECT_FALSE(harness.inCallbackSawUnexpectedRc.load(std::memory_order_acquire));
        NUDDC_EXPECT_FALSE(harness.inCallbackSawBackwardOrZero.load(std::memory_order_acquire));
        NUDDC_EXPECT_GE(harness.inCallbackObservedPos.load(std::memory_order_acquire), posBefore);
        NUDDC_EXPECT_EQ(harness.inCallbackPollsDuringStop.load(std::memory_order_acquire), 16U);

        /* Post-stop invariants: m_running cleared, m_stoppingWorker cleared, sPos resets to 0. */
        NUDDC_EXPECT_FALSE(harness.running.load(std::memory_order_acquire));
        NUDDC_EXPECT_FALSE(harness.stoppingWorker.load(std::memory_order_acquire));
        NUDDC_EXPECT_FALSE(harness.worker.IsRunning());
        NUDDC_EXPECT_FALSE(harness.worker.HasThreadHandle());
        NUDDC_EXPECT_GE(harness.resetGen.load(std::memory_order_acquire), 1ULL);

        ASIOSamples sAfter{};
        ASIOTimeStamp tAfter{};
        NUDDC_EXPECT_EQ(harness.GetSamplePosition(&sAfter, &tAfter), ASE_OK);
        NUDDC_EXPECT_EQ(UnpackAsioSamplesU64(sAfter), 0ULL);
    }

    /* Part 2: Re-entrant stop() inside bufferSwitch() while peer stop() is joining must not deadlock */
    {
        ShmStoreRelease64(&shm.hdr->Producer.WriteFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, 0ULL);
        ShmStoreRelease64(&shm.hdr->Consumer.PresentedFrames, 144000ULL);

        harness.worker.ResetPositionTracking();
        NUDDC_ASSERT_TRUE(harness.worker.Start(cfg));
        harness.running.store(true, std::memory_order_release);

        ResetEvent(harness.hInCallback);
        ResetEvent(harness.hAllowCallbackExit);
        harness.inCallbackReentrantRc.store(ASE_InvalidMode, std::memory_order_release);
        harness.reentrantStopInTrap.store(true, std::memory_order_release);
        harness.trapNextCallback.store(true, std::memory_order_release);

        const uint64_t tWake0 = GetTickCount64();
        DWORD waitCb = WAIT_TIMEOUT;
        while (waitCb != WAIT_OBJECT_0 && (GetTickCount64() - tWake0) < 3000ULL) {
            wakeWorker();
            waitCb = WaitForSingleObject(harness.hInCallback, 25U);
        }
        NUDDC_ASSERT_TRUE(waitCb == WAIT_OBJECT_0);

        std::atomic<ASIOError> peerStopRc{ASE_InvalidMode};
        std::thread peerStopThread([&]() {
            peerStopRc.store(harness.Stop(), std::memory_order_release);
        });

        const uint64_t tStop0 = GetTickCount64();
        while ((harness.worker.IsRunning() || !harness.stoppingWorker.load(std::memory_order_acquire)) &&
               (GetTickCount64() - tStop0) < 3000ULL) {
            SwitchToThread();
        }
        NUDDC_EXPECT_TRUE(harness.stoppingWorker.load(std::memory_order_acquire));

        SetEvent(harness.hAllowCallbackExit);
        peerStopThread.join();

        NUDDC_EXPECT_EQ(peerStopRc.load(std::memory_order_acquire), ASE_OK);
        NUDDC_EXPECT_EQ(harness.inCallbackReentrantRc.load(std::memory_order_acquire), ASE_OK);
        NUDDC_EXPECT_FALSE(harness.running.load(std::memory_order_acquire));
        NUDDC_EXPECT_FALSE(harness.stoppingWorker.load(std::memory_order_acquire));
        NUDDC_EXPECT_FALSE(harness.worker.HasThreadHandle());
    }

    g_r5a1Harness = nullptr;
}

NUDDC_TEST(H1_ColdRegNotifyWatcherAndDekkerHandoff) {
    /*
     * H-1 regression (isolated HKCU test subkey):
     *   1. Fresh/absent subkey is created via RegCreateKeyExW, hArmedEvent signals promptly (R1),
     *      thread runs at THREAD_PRIORITY_BELOW_NORMAL (R2), and stays at 0 idle wakeups (R3).
     *   2. Writing PreferredBufferFrames wakes RegNotifyChangeKeyValue immediately (< 500 ms).
     *   3. Pre-start HKCU edit is caught immediately by R4 arm-before-check before hArmedEvent.
     *   4. Cancel event terminates pure-playback watcher cleanly with 0 leaked handles.
     *   5. R5 Dekker handoff:
     *      - Panel exit + grace expiry while playbackWatchActive==true clears panelProcessActive
     *        and transitions seamlessly into INFINITE playback wait (catches subsequent HKCU edit).
     *      - Panel exit + grace expiry while playbackWatchActive==false clears panelProcessActive
     *        and exits autonomously.
     *      - Early break on checkChange()==true while panel handle is open still clears panelProcessActive.
     */
    wchar_t subKey[128]{};
    const unsigned long pid  = static_cast<unsigned long>(GetCurrentProcessId());
    const unsigned long tick = static_cast<unsigned long>(GetTickCount64() & 0xFFFFFFFFULL);
    swprintf_s(subKey, _countof(subKey),
               L"Software\\NuddcUnofficial\\_Test_H1_RegWatch_%lu_%lu", pid, tick);

    struct SubKeyGuard {
        const wchar_t* path;
        ~SubKeyGuard() {
            (void)RegDeleteTreeW(HKEY_CURRENT_USER, path);
        }
    } cleanup{subKey};

    (void)RegDeleteTreeW(HKEY_CURRENT_USER, subKey);

    auto readTestPrefBuf = [&]() -> uint32_t {
        DWORD val = NUDDC_PREF_BUF_AUTO;
        DWORD cb  = sizeof(val);
        const LSTATUS st = RegGetValueW(HKEY_CURRENT_USER, subKey, L"PreferredBufferFrames",
                                        RRF_RT_REG_DWORD, nullptr, &val, &cb);
        return (st == ERROR_SUCCESS) ? static_cast<uint32_t>(val) : NUDDC_PREF_BUF_AUTO;
    };

    auto writeTestPrefBuf = [&](uint32_t val) -> bool {
        HKEY hKey = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, subKey, 0, nullptr, REG_OPTION_NON_VOLATILE,
                            KEY_SET_VALUE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
            return false;
        }
        const DWORD dw = static_cast<DWORD>(val);
        const LSTATUS st = RegSetValueExW(hKey, L"PreferredBufferFrames", 0, REG_DWORD,
                                          reinterpret_cast<const BYTE*>(&dw), sizeof(dw));
        RegCloseKey(hKey);
        return st == ERROR_SUCCESS;
    };

    HANDLE hCancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE hArmed  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    NUDDC_ASSERT_TRUE(hCancel != nullptr && hArmed != nullptr);

    /* (1) Fresh/absent subkey + 0 idle wakeups + immediate wake on PreferredBufferFrames write */
    {
        std::atomic<uint64_t> bufGen{1ULL};
        std::atomic<bool>     panelActive{false};
        std::atomic<bool>     playbackActive{true};
        std::atomic<uint32_t> observedReg{NUDDC_PREF_BUF_AUTO};
        std::atomic<uint32_t> resetNotifies{0U};
        std::atomic<int>      observedPriority{0};
        uint32_t              wakeups = 0U;

        ResetEvent(hCancel);
        ResetEvent(hArmed);

        struct Args {
            const wchar_t*             subKey;
            HANDLE                     hCancel;
            HANDLE                     hArmed;
            std::atomic<uint64_t>*     bufGen;
            std::atomic<bool>*         panelActive;
            std::atomic<bool>*         playbackActive;
            std::atomic<uint32_t>*     observedReg;
            std::atomic<uint32_t>*     resetNotifies;
            std::atomic<int>*          observedPriority;
            uint32_t*                  wakeups;
            decltype(readTestPrefBuf)* readFn;

            static bool CheckChange(void* ctx, uint64_t /*expectedGen*/) noexcept {
                auto* a = static_cast<Args*>(ctx);
                const uint32_t cur  = (*a->readFn)();
                const uint32_t prev = a->observedReg->load(std::memory_order_acquire);
                uint32_t rec = 0U;
                if (ShouldRequestResetOnPrefBufRegChange(prev, cur, 44100U, 1024U, rec)) {
                    a->observedReg->store(cur, std::memory_order_release);
                    a->resetNotifies->fetch_add(1U, std::memory_order_release);
                    return true;
                }
                return false;
            }

            static DWORD WINAPI ThreadProc(LPVOID p) noexcept {
                auto* a = static_cast<Args*>(p);
                a->observedPriority->store(GetThreadPriority(GetCurrentThread()), std::memory_order_release);
                PrefBufRegWatcherConfig wcfg{};
                wcfg.regSubKey           = a->subKey;
                wcfg.hProcess            = nullptr;
                wcfg.hCancelEvent        = a->hCancel;
                wcfg.hArmedEvent         = a->hArmed;
                wcfg.bufferGen           = a->bufGen;
                wcfg.expectedBufGen      = 1ULL;
                wcfg.panelProcessActive  = a->panelActive;
                wcfg.playbackWatchActive = a->playbackActive;
                wcfg.postExitWatchMs     = 120000ULL;
                wcfg.checkChange         = &Args::CheckChange;
                wcfg.checkCtx            = a;
                wcfg.outWakeups          = a->wakeups;
                RunPrefBufRegWatcher(wcfg);
                return 0;
            }
        } args{subKey, hCancel, hArmed, &bufGen, &panelActive, &playbackActive,
               &observedReg, &resetNotifies, &observedPriority, &wakeups, &readTestPrefBuf};

        HANDLE hThread = CreateThread(
            nullptr, 0, &Args::ThreadProc, &args, CREATE_SUSPENDED, nullptr);
        NUDDC_ASSERT_TRUE(hThread != nullptr);
        NUDDC_EXPECT_TRUE(SetThreadPriority(hThread, THREAD_PRIORITY_BELOW_NORMAL) != FALSE);
        NUDDC_ASSERT_TRUE(ResumeThread(hThread) != static_cast<DWORD>(-1));

        NUDDC_EXPECT_EQ(WaitForSingleObject(hArmed, 2000U), static_cast<DWORD>(WAIT_OBJECT_0));
        NUDDC_EXPECT_EQ(observedPriority.load(std::memory_order_acquire), THREAD_PRIORITY_BELOW_NORMAL);

        /* Idle period: 0 polling wakeups while unchanged */
        Sleep(250U);
        NUDDC_EXPECT_EQ(WaitForSingleObject(hThread, 0U), static_cast<DWORD>(WAIT_TIMEOUT));
        NUDDC_EXPECT_EQ(wakeups, 0U);
        NUDDC_EXPECT_EQ(resetNotifies.load(std::memory_order_acquire), 0U);

        /* External HKCU write wakes immediately and fires notification */
        NUDDC_ASSERT_TRUE(writeTestPrefBuf(NUDDC_PREF_BUF_HARMONIC));
        NUDDC_EXPECT_EQ(WaitForSingleObject(hThread, 2000U), static_cast<DWORD>(WAIT_OBJECT_0));
        NUDDC_EXPECT_EQ(resetNotifies.load(std::memory_order_acquire), 1U);
        NUDDC_EXPECT_GE(wakeups, 1U);
        CloseHandle(hThread);
    }

    struct SimpleWatcherCtx {
        decltype(readTestPrefBuf)* readFn;
        uint32_t                   baseReg;
        uint32_t                   rateHz;
        uint32_t                   bufFrames;
        std::atomic<uint32_t>*     resetNotifies;

        static bool CheckMatch(void* ctx, uint64_t /*gen*/) noexcept {
            auto* c = static_cast<SimpleWatcherCtx*>(ctx);
            uint32_t rec = 0U;
            if (ShouldRequestResetOnPrefBufRegChange(c->baseReg, (*c->readFn)(), c->rateHz, c->bufFrames, rec)) {
                if (c->resetNotifies != nullptr) {
                    c->resetNotifies->fetch_add(1U, std::memory_order_release);
                }
                return true;
            }
            return false;
        }

        static bool NeverChange(void* /*ctx*/, uint64_t /*gen*/) noexcept {
            return false;
        }
    };

    /* (2) R4: Pre-start HKCU edit is caught during initial check BEFORE hArmedEvent */
    {
        NUDDC_ASSERT_TRUE(writeTestPrefBuf(2048U));
        std::atomic<uint64_t> bufGen{1ULL};
        std::atomic<bool>     panelActive{false};
        std::atomic<bool>     playbackActive{true};
        std::atomic<uint32_t> resetNotifies{0U};
        uint32_t              wakeups = 0U;
        SimpleWatcherCtx      sctx{&readTestPrefBuf, NUDDC_PREF_BUF_AUTO, 48000U, 1024U, &resetNotifies};

        ResetEvent(hCancel);
        ResetEvent(hArmed);

        PrefBufRegWatcherConfig wcfg{};
        wcfg.regSubKey           = subKey;
        wcfg.hProcess            = nullptr;
        wcfg.hCancelEvent        = hCancel;
        wcfg.hArmedEvent         = hArmed;
        wcfg.bufferGen           = &bufGen;
        wcfg.expectedBufGen      = 1ULL;
        wcfg.panelProcessActive  = &panelActive;
        wcfg.playbackWatchActive = &playbackActive;
        wcfg.postExitWatchMs     = 120000ULL;
        wcfg.checkChange         = &SimpleWatcherCtx::CheckMatch;
        wcfg.checkCtx            = &sctx;
        wcfg.outWakeups          = &wakeups;

        std::thread t([&]() { RunPrefBufRegWatcher(wcfg); });
        NUDDC_EXPECT_EQ(WaitForSingleObject(hArmed, 2000U), static_cast<DWORD>(WAIT_OBJECT_0));
        t.join();
        NUDDC_EXPECT_EQ(resetNotifies.load(std::memory_order_acquire), 1U);
        NUDDC_EXPECT_EQ(wakeups, 0U);
    }

    /* (3) Pure-playback cancel exits cleanly with 0 wakeups */
    {
        std::atomic<uint64_t> bufGen{1ULL};
        std::atomic<bool>     panelActive{false};
        std::atomic<bool>     playbackActive{true};
        uint32_t              wakeups = 0U;

        ResetEvent(hCancel);
        ResetEvent(hArmed);

        PrefBufRegWatcherConfig wcfg{};
        wcfg.regSubKey           = subKey;
        wcfg.hProcess            = nullptr;
        wcfg.hCancelEvent        = hCancel;
        wcfg.hArmedEvent         = hArmed;
        wcfg.bufferGen           = &bufGen;
        wcfg.expectedBufGen      = 1ULL;
        wcfg.panelProcessActive  = &panelActive;
        wcfg.playbackWatchActive = &playbackActive;
        wcfg.postExitWatchMs     = 120000ULL;
        wcfg.checkChange         = &SimpleWatcherCtx::NeverChange;
        wcfg.checkCtx            = nullptr;
        wcfg.outWakeups          = &wakeups;

        std::thread t([&]() { RunPrefBufRegWatcher(wcfg); });
        NUDDC_EXPECT_EQ(WaitForSingleObject(hArmed, 2000U), static_cast<DWORD>(WAIT_OBJECT_0));
        Sleep(120U);
        NUDDC_EXPECT_EQ(wakeups, 0U);
        SetEvent(hCancel);
        t.join();
        NUDDC_EXPECT_EQ(wakeups, 0U);
    }

    /* (4) R5 Dekker handoff: panel exit + grace expiry with playbackWatchActive==true stays alive */
    {
        NUDDC_ASSERT_TRUE(writeTestPrefBuf(NUDDC_PREF_BUF_AUTO));
        HANDLE hFakeProcOrig = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hFakeProcDup  = nullptr;
        NUDDC_ASSERT_TRUE(hFakeProcOrig != nullptr);
        NUDDC_ASSERT_TRUE(DuplicateHandle(GetCurrentProcess(), hFakeProcOrig,
                                          GetCurrentProcess(), &hFakeProcDup,
                                          0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE);

        std::atomic<uint64_t> bufGen{1ULL};
        std::atomic<bool>     panelActive{true};
        std::atomic<bool>     playbackActive{true};
        std::atomic<uint32_t> resetNotifies{0U};
        uint32_t              wakeups = 0U;
        SimpleWatcherCtx      sctx{&readTestPrefBuf, NUDDC_PREF_BUF_AUTO, 48000U, 1024U, &resetNotifies};

        ResetEvent(hCancel);
        ResetEvent(hArmed);

        PrefBufRegWatcherConfig wcfg{};
        wcfg.regSubKey           = subKey;
        wcfg.hProcess            = hFakeProcDup;
        wcfg.hCancelEvent        = hCancel;
        wcfg.hArmedEvent         = hArmed;
        wcfg.bufferGen           = &bufGen;
        wcfg.expectedBufGen      = 1ULL;
        wcfg.panelProcessActive  = &panelActive;
        wcfg.playbackWatchActive = &playbackActive;
        wcfg.postExitWatchMs     = 40ULL;
        wcfg.checkChange         = &SimpleWatcherCtx::CheckMatch;
        wcfg.checkCtx            = &sctx;
        wcfg.outWakeups          = &wakeups;

        std::thread t([&]() { RunPrefBufRegWatcher(wcfg); });
        NUDDC_EXPECT_EQ(WaitForSingleObject(hArmed, 2000U), static_cast<DWORD>(WAIT_OBJECT_0));
        NUDDC_EXPECT_TRUE(panelActive.load(std::memory_order_seq_cst));

        /* Simulate panel exit -> grace period expires -> clears panelActive, stays alive for playback */
        SetEvent(hFakeProcOrig);
        const uint64_t tGrace = GetTickCount64();
        while (panelActive.load(std::memory_order_seq_cst) && (GetTickCount64() - tGrace) < 2000ULL) {
            Sleep(5U);
        }
        NUDDC_EXPECT_FALSE(panelActive.load(std::memory_order_seq_cst));
        Sleep(80U);
        NUDDC_EXPECT_EQ(resetNotifies.load(std::memory_order_acquire), 0U);

        /* Post-grace HKCU write must still be caught immediately while playback is active */
        NUDDC_ASSERT_TRUE(writeTestPrefBuf(2048U));
        t.join();
        NUDDC_EXPECT_EQ(resetNotifies.load(std::memory_order_acquire), 1U);
        CloseHandle(hFakeProcOrig);
    }

    /* (5) R5 Dekker handoff: panel exit + grace expiry with playbackWatchActive==false exits cleanly */
    {
        HANDLE hFakeProcOrig = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hFakeProcDup  = nullptr;
        NUDDC_ASSERT_TRUE(hFakeProcOrig != nullptr);
        NUDDC_ASSERT_TRUE(DuplicateHandle(GetCurrentProcess(), hFakeProcOrig,
                                          GetCurrentProcess(), &hFakeProcDup,
                                          0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE);

        std::atomic<uint64_t> bufGen{1ULL};
        std::atomic<bool>     panelActive{true};
        std::atomic<bool>     playbackActive{false};

        ResetEvent(hCancel);
        ResetEvent(hArmed);

        PrefBufRegWatcherConfig wcfg{};
        wcfg.regSubKey           = subKey;
        wcfg.hProcess            = hFakeProcDup;
        wcfg.hCancelEvent        = hCancel;
        wcfg.hArmedEvent         = hArmed;
        wcfg.bufferGen           = &bufGen;
        wcfg.expectedBufGen      = 1ULL;
        wcfg.panelProcessActive  = &panelActive;
        wcfg.playbackWatchActive = &playbackActive;
        wcfg.postExitWatchMs     = 40ULL;
        wcfg.checkChange         = &SimpleWatcherCtx::NeverChange;
        wcfg.checkCtx            = nullptr;
        wcfg.outWakeups          = nullptr;

        std::thread t([&]() { RunPrefBufRegWatcher(wcfg); });
        NUDDC_EXPECT_EQ(WaitForSingleObject(hArmed, 2000U), static_cast<DWORD>(WAIT_OBJECT_0));
        SetEvent(hFakeProcOrig);
        t.join();
        NUDDC_EXPECT_FALSE(panelActive.load(std::memory_order_seq_cst));
        CloseHandle(hFakeProcOrig);
    }

    /* (6) R5: Early exit on checkChange()==true while panel process still alive clears panelActive */
    {
        NUDDC_ASSERT_TRUE(writeTestPrefBuf(NUDDC_PREF_BUF_AUTO));
        HANDLE hFakeProcOrig = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hFakeProcDup  = nullptr;
        NUDDC_ASSERT_TRUE(hFakeProcOrig != nullptr);
        NUDDC_ASSERT_TRUE(DuplicateHandle(GetCurrentProcess(), hFakeProcOrig,
                                          GetCurrentProcess(), &hFakeProcDup,
                                          0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE);

        std::atomic<uint64_t> bufGen{1ULL};
        std::atomic<bool>     panelActive{true};
        std::atomic<bool>     playbackActive{false};
        SimpleWatcherCtx      sctx{&readTestPrefBuf, NUDDC_PREF_BUF_AUTO, 48000U, 1024U, nullptr};

        ResetEvent(hCancel);
        ResetEvent(hArmed);

        PrefBufRegWatcherConfig wcfg{};
        wcfg.regSubKey           = subKey;
        wcfg.hProcess            = hFakeProcDup;
        wcfg.hCancelEvent        = hCancel;
        wcfg.hArmedEvent         = hArmed;
        wcfg.bufferGen           = &bufGen;
        wcfg.expectedBufGen      = 1ULL;
        wcfg.panelProcessActive  = &panelActive;
        wcfg.playbackWatchActive = &playbackActive;
        wcfg.postExitWatchMs     = 120000ULL;
        wcfg.checkChange         = &SimpleWatcherCtx::CheckMatch;
        wcfg.checkCtx            = &sctx;
        wcfg.outWakeups          = nullptr;

        std::thread t([&]() { RunPrefBufRegWatcher(wcfg); });
        NUDDC_EXPECT_EQ(WaitForSingleObject(hArmed, 2000U), static_cast<DWORD>(WAIT_OBJECT_0));
        NUDDC_ASSERT_TRUE(writeTestPrefBuf(4096U));
        t.join();
        NUDDC_EXPECT_FALSE(panelActive.load(std::memory_order_seq_cst));
        CloseHandle(hFakeProcOrig);
    }

    /* (7) #254 Fix #1: controlPanel() vs concurrent re-entrant stop() cannot leak playbackActive==true */
    {
        HANDLE hFakeProcOrig = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hFakeProcDup  = nullptr;
        NUDDC_ASSERT_TRUE(hFakeProcOrig != nullptr);
        NUDDC_ASSERT_TRUE(DuplicateHandle(GetCurrentProcess(), hFakeProcOrig,
                                          GetCurrentProcess(), &hFakeProcDup,
                                          0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE);

        std::atomic<uint64_t> bufGen{1ULL};
        std::atomic<bool>     running{true};
        std::atomic<bool>     panelActive{false};
        std::atomic<bool>     playbackActive{true};

        /* controlPanel() snapshots keepPlaybackWatch while running==true; concurrent re-entrant
           stop() clears playbackActive+running before lock, then re-clears playbackActive inside lock. */
        const bool keepWhileRunning =
            playbackActive.load(std::memory_order_seq_cst) && running.load(std::memory_order_acquire);
        NUDDC_EXPECT_TRUE(keepWhileRunning);
        playbackActive.store(false, std::memory_order_seq_cst);
        running.store(false, std::memory_order_release);

        /* controlPanel() restores keepPlaybackWatch and starts panel watcher */
        playbackActive.store(keepWhileRunning, std::memory_order_seq_cst);
        panelActive.store(true, std::memory_order_seq_cst);

        ResetEvent(hCancel);
        ResetEvent(hArmed);

        PrefBufRegWatcherConfig wcfg{};
        wcfg.regSubKey           = subKey;
        wcfg.hProcess            = hFakeProcDup;
        wcfg.hCancelEvent        = hCancel;
        wcfg.hArmedEvent         = hArmed;
        wcfg.bufferGen           = &bufGen;
        wcfg.expectedBufGen      = 1ULL;
        wcfg.panelProcessActive  = &panelActive;
        wcfg.playbackWatchActive = &playbackActive;
        wcfg.postExitWatchMs     = 40ULL;
        wcfg.checkChange         = &SimpleWatcherCtx::NeverChange;
        wcfg.checkCtx            = nullptr;
        wcfg.outWakeups          = nullptr;

        std::thread t([&]() { RunPrefBufRegWatcher(wcfg); });
        NUDDC_EXPECT_EQ(WaitForSingleObject(hArmed, 2000U), static_cast<DWORD>(WAIT_OBJECT_0));

        /* Re-entrant stop() acquires lifecycleLock and re-clears playbackActive (#254 Fix #1) */
        playbackActive.store(false, std::memory_order_seq_cst);

        /* Panel exits -> grace elapses -> watcher MUST exit autonomously (no permanent idle thread) */
        SetEvent(hFakeProcOrig);
        t.join();
        NUDDC_EXPECT_FALSE(panelActive.load(std::memory_order_seq_cst));
        NUDDC_EXPECT_FALSE(playbackActive.load(std::memory_order_seq_cst));

        /* If controlPanel() enters after running==false, keepPlaybackWatch is immediately false */
        playbackActive.store(true, std::memory_order_seq_cst);
        const bool keepAfterStop =
            playbackActive.load(std::memory_order_seq_cst) && running.load(std::memory_order_acquire);
        NUDDC_EXPECT_FALSE(keepAfterStop);
        CloseHandle(hFakeProcOrig);
    }

    /* (8) #254 Fix #2: 1 s !regArmed retry timeout recovering regArmed->true must NOT expire 120 s grace */
    {
        NUDDC_EXPECT_FALSE(ShouldExpirePrefBufGrace(true, false, WAIT_TIMEOUT, 1000ULL, 120000ULL));
        NUDDC_EXPECT_FALSE(ShouldExpirePrefBufGrace(true, false, WAIT_TIMEOUT, 119999ULL, 120000ULL));
        NUDDC_EXPECT_TRUE(ShouldExpirePrefBufGrace(true, false, WAIT_TIMEOUT, 120000ULL, 120000ULL));
        NUDDC_EXPECT_TRUE(ShouldExpirePrefBufGrace(true, true, WAIT_TIMEOUT, 119990ULL, 120000ULL));
        NUDDC_EXPECT_FALSE(ShouldExpirePrefBufGrace(true, true, WAIT_OBJECT_0 + 1U, 1000ULL, 120000ULL));
        NUDDC_EXPECT_FALSE(ShouldExpirePrefBufGrace(false, true, WAIT_TIMEOUT, 120000ULL, 120000ULL));
    }

    /* (9) #254 Fix #3: On early !shouldRun exit, panelActive MUST be false strictly BEFORE hArmedEvent */
    {
        NUDDC_ASSERT_TRUE(writeTestPrefBuf(2048U));
        HANDLE hFakeProcOrig = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE hFakeProcDup  = nullptr;
        NUDDC_ASSERT_TRUE(hFakeProcOrig != nullptr);
        NUDDC_ASSERT_TRUE(DuplicateHandle(GetCurrentProcess(), hFakeProcOrig,
                                          GetCurrentProcess(), &hFakeProcDup,
                                          0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE);

        std::atomic<uint64_t> bufGen{1ULL};
        std::atomic<bool>     panelActive{true};
        std::atomic<bool>     playbackActive{false};
        SimpleWatcherCtx      sctx{&readTestPrefBuf, NUDDC_PREF_BUF_AUTO, 48000U, 1024U, nullptr};

        ResetEvent(hCancel);
        ResetEvent(hArmed);

        PrefBufRegWatcherConfig wcfg{};
        wcfg.regSubKey           = subKey;
        wcfg.hProcess            = hFakeProcDup;
        wcfg.hCancelEvent        = hCancel;
        wcfg.hArmedEvent         = hArmed;
        wcfg.bufferGen           = &bufGen;
        wcfg.expectedBufGen      = 1ULL;
        wcfg.panelProcessActive  = &panelActive;
        wcfg.playbackWatchActive = &playbackActive;
        wcfg.postExitWatchMs     = 120000ULL;
        wcfg.checkChange         = &SimpleWatcherCtx::CheckMatch;
        wcfg.checkCtx            = &sctx;
        wcfg.outWakeups          = nullptr;

        std::thread t([&]() { RunPrefBufRegWatcher(wcfg); });
        NUDDC_EXPECT_EQ(WaitForSingleObject(hArmed, 2000U), static_cast<DWORD>(WAIT_OBJECT_0));
        /* Immediately after hArmedEvent (BEFORE t.join()), panelActive MUST already be false */
        NUDDC_EXPECT_FALSE(panelActive.load(std::memory_order_seq_cst));
        t.join();
        CloseHandle(hFakeProcOrig);
    }

    CloseHandle(hCancel);
    CloseHandle(hArmed);
}

NUDDC_TEST(H4_AsioStartPrerollAndBusyReprime) {
    /*
     * H-4 (ASIO half) regression:
     *   1. ResolveAsioUrbAndQueueFromStats + ComputeAsioPrerollFrames produces full ASIO
     *      16 ms x Q3 preroll even when NUDDC_STATS_OUT reports StreamOwner == NUDDC_OWNER_WASAPI,
     *      EffectiveUrbMs == 2, EffectiveQueueCount == 2, and NUDDC_CLAMP_WAVERT_BUFFER.
     *   2. StartKernelStreamWithBusyReprimeCore re-primes prerollFrames, NotifyThreshold,
     *      WriteFrameIndex, Buffer B interleave, and reqSimd when ERROR_BUSY wait observes
     *      mid-wait live tuning expansion (2 ms x Q2 / 1x / SSE2 -> 16 ms x Q3 / 2x / SSE2_NT),
     *      and resets NotifyEvent before EVERY IOCTL_NUDDC_START attempt (#247 R2).
     */
    constexpr uint32_t kRateHz    = 48000U;
    constexpr uint32_t kBufFrames = 1024U;
    constexpr uint32_t kRingCap   = 32768U;

    /* Part 1: WASAPI-clamped stats must resolve to full ASIO 16 ms x Q3 preroll */
    {
        NUDDC_STATS_OUT stats{};
        stats.StreamOwner                       = NUDDC_OWNER_WASAPI;
        stats.SampleRateHz                      = kRateHz;
        stats.CurrentTuning.UrbMs               = 16U;
        stats.CurrentTuning.UrbQueueCount       = 3U;
        stats.CurrentTuning.EffectiveUrbMs      = 2U;
        stats.CurrentTuning.EffectiveQueueCount = 2U;
        stats.CurrentTuning.ClampedFlags        = NUDDC_CLAMP_WAVERT_BUFFER;

        uint32_t resolvedUrb   = 0U;
        uint32_t resolvedQueue = 0U;
        ResolveAsioUrbAndQueueFromStats(stats, kRateHz, resolvedUrb, resolvedQueue);
        NUDDC_EXPECT_EQ(resolvedUrb, 16U);
        NUDDC_EXPECT_EQ(resolvedQueue, 3U);

        uint32_t lowAsio   = 0U;
        uint32_t lowWasapi = 0U;
        const uint32_t prerollAsio   = ComputeAsioPrerollFrames(kBufFrames, resolvedUrb, kRateHz, kRingCap, resolvedQueue, 1U, &lowAsio);
        const uint32_t prerollWasapi = ComputeAsioPrerollFrames(kBufFrames, 2U, kRateHz, kRingCap, 2U, 1U, &lowWasapi);
        NUDDC_EXPECT_TRUE(prerollAsio > prerollWasapi);
        NUDDC_EXPECT_GE(prerollAsio, 4608U);
        NUDDC_EXPECT_GE(lowAsio, 2304U);
    }

    /* Part 2: Simulated ERROR_BUSY retry with mid-wait expansion & SIMD refresh */
    {
        TestShm shm;
        NUDDC_ASSERT_TRUE(shm.raw != nullptr);
        std::vector<int32_t> bufBL(kBufFrames, 0), bufBR(kBufFrames, 0);
        for (uint32_t i = 0U; i < kBufFrames; ++i) {
            bufBL[i] = SampleL(i + 500U);
            bufBR[i] = SampleR(i + 500U);
        }

        AsioStartPrimeParams cur{};
        cur.urbMs      = 2U;
        cur.queueCount = 2U;
        cur.batchMult  = 1U;
        cur.simdMode   = NUDDC_SIMD_SSE2;

        uint32_t expectedExpandedLow = 0U;
        const uint32_t expectedExpandedPreroll = ComputeAsioPrerollFrames(
            kBufFrames, 16U, kRateHz, kRingCap, 3U, 2U, &expectedExpandedLow);
        const uint32_t initialExpectedPreroll = ComputeAsioPrerollFrames(
            kBufFrames, 2U, kRateHz, kRingCap, 2U, 1U, nullptr);
        NUDDC_EXPECT_TRUE(expectedExpandedPreroll > initialExpectedPreroll);

        uint32_t primeCalls     = 0U;
        uint32_t resetCalls     = 0U;
        uint32_t ioctlAttempts  = 0U;
        uint32_t lastPrimedSimd = 0xFFFFFFFFU;
        uint32_t finalPreroll   = 0U;
        DWORD    lastErr        = ERROR_SUCCESS;

        const bool ok = StartKernelStreamWithBusyReprimeCore(
            8U,
            cur,
            finalPreroll,
            lastErr,
            [](uint32_t /*attempt*/) noexcept -> bool { return true; },
            [&](AsioStartPrimeParams& next) noexcept {
                /* On attempt 2 (after 2nd ERROR_BUSY sleep), live tuning expanded to 16 ms x Q3 / 2x / SSE2_NT */
                if (ioctlAttempts >= 2U) {
                    next.urbMs      = 16U;
                    next.queueCount = 3U;
                    next.batchMult  = 2U;
                    next.simdMode   = NUDDC_SIMD_SSE2_NT;
                }
            },
            [&](const AsioStartPrimeParams& p) noexcept -> uint32_t {
                ++primeCalls;
                lastPrimedSimd = p.simdMode;
                uint32_t low = 0U;
                const uint32_t primed = ComputeAsioPrerollFrames(
                    kBufFrames, p.urbMs, kRateHz, kRingCap, p.queueCount, p.batchMult, &low);
                const uint32_t prefill = (std::min)(kBufFrames, primed);
                const uint32_t silence = primed - prefill;
                if (silence > 0U) {
                    WriteSilenceToRingForMode(shm.ring, kRingCap, 0ULL, silence, NUDDC_SILENCE_WORD_PCM, p.simdMode);
                }
                ResolvePcmS32InterleaverForMode(p.simdMode)(
                    shm.ring + static_cast<size_t>(silence) * 2U, bufBL.data(), bufBR.data(), prefill);
                ShmStoreRelease32(&shm.hdr->Producer.NotifyThreshold, low);
                ShmStoreRelease64(&shm.hdr->Producer.WriteFrameIndex, static_cast<uint64_t>(primed));
                return primed;
            },
            [&]() noexcept { ++resetCalls; },
            [&](DWORD& err) noexcept -> bool {
                ++ioctlAttempts;
                if (ioctlAttempts <= 2U) {
                    err = ERROR_BUSY;
                    return false;
                }
                err = ERROR_SUCCESS;
                return true;
            });

        NUDDC_EXPECT_TRUE(ok);
        NUDDC_EXPECT_EQ(lastErr, static_cast<DWORD>(ERROR_SUCCESS));
        NUDDC_EXPECT_EQ(ioctlAttempts, 3U);
        NUDDC_EXPECT_EQ(resetCalls, 3U);
        NUDDC_EXPECT_EQ(primeCalls, 2U);
        NUDDC_EXPECT_EQ(lastPrimedSimd, static_cast<uint32_t>(NUDDC_SIMD_SSE2_NT));
        NUDDC_EXPECT_EQ(finalPreroll, expectedExpandedPreroll);
        NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold), expectedExpandedLow);
        NUDDC_EXPECT_EQ(ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex), static_cast<uint64_t>(expectedExpandedPreroll));

        /* Verify leading silence + intact Buffer B at tail of expanded preroll */
        const uint32_t tailStart = expectedExpandedPreroll - kBufFrames;
        for (uint32_t i = 0U; i < tailStart; ++i) {
            NUDDC_EXPECT_EQ(shm.ring[i * 2U], 0);
            NUDDC_EXPECT_EQ(shm.ring[i * 2U + 1U], 0);
        }
        for (uint32_t i = 0U; i < kBufFrames; ++i) {
            NUDDC_EXPECT_EQ(shm.ring[(tailStart + i) * 2U], bufBL[i]);
            NUDDC_EXPECT_EQ(shm.ring[(tailStart + i) * 2U + 1U], bufBR[i]);
        }
    }

    /* Part 3: Cancel during ERROR_BUSY retry aborts cleanly with ERROR_OPERATION_ABORTED */
    {
        AsioStartPrimeParams cur{};
        uint32_t preroll = 0U;
        DWORD    err     = ERROR_SUCCESS;
        const bool ok = StartKernelStreamWithBusyReprimeCore(
            8U, cur, preroll, err,
            [](uint32_t attempt) noexcept -> bool { return attempt == 0U; },
            [](AsioStartPrimeParams&) noexcept {},
            [](const AsioStartPrimeParams&) noexcept -> uint32_t { return 2048U; },
            []() noexcept {},
            [](DWORD& ioErr) noexcept -> bool { ioErr = ERROR_BUSY; return false; });
        NUDDC_EXPECT_FALSE(ok);
        NUDDC_EXPECT_EQ(err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));
    }
}

NUDDC_TEST(M4_LatencyNotifierDekkerSeqCstCoalescingStress) {
    /*
     * M-4 regression:
     *   Stress-tests the exact seq_cst Store-Load Dekker coalescing state machine used by
     *   NuddcAsioDriver::LaunchAsyncLatenciesChangedNotifier() and LatencyNotifierThreadProc()
     *   across 60,000 concurrent producer/consumer transitions, asserting 0 lost notifications
     *   and strict single-flight exclusivity.
     */
    constexpr uint64_t kExpectedGen = 1ULL;
    constexpr uint32_t kIterations  = 60000U;

    std::atomic<uint64_t> inFlightGen{0ULL};
    std::atomic<bool>     pending{false};
    std::atomic<uint32_t> publishedLatency{0U};
    std::atomic<uint32_t> observedLatency{0U};
    std::atomic<uint32_t> wakeCount{0U};
    std::atomic<uint32_t> activeConsumers{0U};
    std::atomic<bool>     overlapViolation{false};
    std::atomic<bool>     stopConsumer{false};
    std::atomic<uint32_t> launchTickets{0U};

    std::thread consumer([&]() {
        uint32_t seenTickets = 0U;
        for (;;) {
            while (launchTickets.load(std::memory_order_acquire) == seenTickets) {
                if (stopConsumer.load(std::memory_order_acquire) &&
                    launchTickets.load(std::memory_order_acquire) == seenTickets) {
                    return;
                }
                _mm_pause();
            }
            ++seenTickets;

            if (activeConsumers.fetch_add(1U, std::memory_order_acq_rel) != 0U) {
                overlapViolation.store(true, std::memory_order_release);
            }

            bool releasedInFlight = false;
            for (;;) {
                pending.store(false, std::memory_order_seq_cst);
                const uint32_t snap = publishedLatency.load(std::memory_order_seq_cst);
                observedLatency.store(snap, std::memory_order_seq_cst);
                wakeCount.fetch_add(1U, std::memory_order_relaxed);

                if (!pending.load(std::memory_order_seq_cst)) {
                    uint64_t expectedInFlight = kExpectedGen;
                    if (!inFlightGen.compare_exchange_strong(
                            expectedInFlight, 0ULL, std::memory_order_seq_cst, std::memory_order_acquire)) {
                        releasedInFlight = true;
                        break;
                    }
                    releasedInFlight = true;
                    if (!pending.load(std::memory_order_seq_cst)) {
                        break;
                    }
                    uint64_t zeroGen = 0ULL;
                    if (!inFlightGen.compare_exchange_strong(
                            zeroGen, kExpectedGen, std::memory_order_seq_cst, std::memory_order_acquire)) {
                        break;
                    }
                    releasedInFlight = false;
                }
            }
            if (!releasedInFlight) {
                uint64_t expectedInFlight = kExpectedGen;
                (void)inFlightGen.compare_exchange_strong(
                    expectedInFlight, 0ULL, std::memory_order_seq_cst, std::memory_order_acquire);
            }
            activeConsumers.fetch_sub(1U, std::memory_order_acq_rel);
        }
    });

    for (uint32_t iter = 1U; iter <= kIterations; ++iter) {
        publishedLatency.store(iter, std::memory_order_seq_cst);

        /* Exact LaunchAsyncLatenciesChangedNotifier seq_cst Dekker trigger */
        pending.store(true, std::memory_order_seq_cst);
        uint64_t curInFlight = inFlightGen.load(std::memory_order_seq_cst);
        bool shouldLaunch = false;
        for (;;) {
            if (curInFlight == kExpectedGen) {
                break;
            }
            if (inFlightGen.compare_exchange_weak(
                    curInFlight, kExpectedGen, std::memory_order_seq_cst, std::memory_order_seq_cst)) {
                shouldLaunch = true;
                break;
            }
        }
        if (shouldLaunch) {
            launchTickets.fetch_add(1U, std::memory_order_release);
        }

        if ((iter & 255U) == 0U) {
            /* Periodic quiesce check: verify every burst drains to exact latest version */
            const uint64_t tDrain = GetTickCount64();
            while ((observedLatency.load(std::memory_order_acquire) != iter ||
                    inFlightGen.load(std::memory_order_acquire) != 0ULL) &&
                   (GetTickCount64() - tDrain) < 3000ULL) {
                _mm_pause();
            }
            NUDDC_EXPECT_EQ(observedLatency.load(std::memory_order_acquire), iter);
        }
    }

    const uint64_t tFinal = GetTickCount64();
    while ((observedLatency.load(std::memory_order_acquire) != kIterations ||
            inFlightGen.load(std::memory_order_acquire) != 0ULL) &&
           (GetTickCount64() - tFinal) < 3000ULL) {
        _mm_pause();
    }
    stopConsumer.store(true, std::memory_order_release);
    consumer.join();

    NUDDC_EXPECT_FALSE(overlapViolation.load(std::memory_order_acquire));
    NUDDC_EXPECT_EQ(observedLatency.load(std::memory_order_acquire), kIterations);
    NUDDC_EXPECT_EQ(inFlightGen.load(std::memory_order_acquire), 0ULL);
    NUDDC_EXPECT_TRUE(wakeCount.load(std::memory_order_acquire) > 0U);
}

namespace {

struct CuT11FenceStressCtx {
    std::atomic<uint64_t> callbacks{ 0ULL };
};

static CuT11FenceStressCtx* g_cuT11Ctx = nullptr;

static void MockCuT11BufferSwitch(ASIOInt32, ASIOBool) {
    if (g_cuT11Ctx != nullptr) {
        g_cuT11Ctx->callbacks.fetch_add(1ULL, std::memory_order_release);
    }
}

}  // namespace

NUDDC_TEST(Stage5_CU_T1_1_PostDekkerLiveTuningNotifyThresholdFenceStress) {
    /*
     * CU-T1-1: Verify post-Dekker SyncLiveTuningCold updates Producer.NotifyThreshold
     * and enforces StoreLoad visibility (ShmStoreLoadFenceStackLocal) across live
     * URB/Queue step-up & step-down races while WAITING is armed:
     *   - Initial sync publishes expected lowWaterMark for 4 ms x Q2 @ 48 kHz
     *   - Consumer thread repeatedly steps ActiveUrbMs/ActiveQueueCount up (4xQ2 -> 16xQ4)
     *     and back down (16xQ4 -> 4xQ2) while concurrently draining frames and executing
     *     exact kernel Dekker wakeup checks (KeMemoryBarrier equivalent -> read WAITING &
     *     NotifyThreshold -> SetEvent when ringFill <= NotifyThreshold).
     *   - Zero missed wakeups, zero stalls, and final NotifyThreshold matches stepped-up watermark.
     */
    TestShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);
    HANDLE hNotify = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    NUDDC_ASSERT_TRUE(hNotify != nullptr);

    constexpr uint32_t kRateHz    = 48000U;
    constexpr uint32_t kBufFrames = 256U;
    constexpr uint32_t kRingCap   = NUDDC_RING_CAPACITY_FRAMES;

    const RingWatermarks wmLow  = ComputeRingWatermarks(kBufFrames, 4U, kRateHz, kRingCap, 2U, 1U);
    const RingWatermarks wmHigh = ComputeRingWatermarks(kBufFrames, 16U, kRateHz, kRingCap, 4U, 1U);
    NUDDC_EXPECT_LT(wmLow.lowWaterMark, wmHigh.lowWaterMark);
    NUDDC_EXPECT_LT(wmLow.targetFill, wmHigh.targetFill);

    shm.hdr->Consumer.StreamState       = NUDDC_STATE_RUNNING;
    shm.hdr->Consumer.ActiveUrbMs       = 4U;
    shm.hdr->Consumer.ActiveQueueCount  = 2U;
    shm.hdr->Consumer.ActiveTuningGen   = 1U;
    shm.hdr->Consumer.RequestedAsioCpu  = NUDDC_CPU_UNCHANGED;
    shm.hdr->Consumer.RequestedSimdMode = NUDDC_SHM_PACK_ASIO_MODE(NUDDC_SIMD_SSE2_NT, 0U);

    int32_t ch0[2][kBufFrames]{};
    int32_t ch1[2][kBufFrames]{};
    CuT11FenceStressCtx ctx{};
    g_cuT11Ctx = &ctx;

    MmcssThreadConfig cfg{};
    cfg.shmHeader              = shm.hdr;
    cfg.ringBase               = shm.ring;
    cfg.ringCapacityFrames     = kRingCap;
    cfg.asioBufferFrames       = kBufFrames;
    cfg.sampleRateHz           = kRateHz;
    cfg.initialUrbMs           = 4U;
    cfg.initialQueueCount      = 2U;
    cfg.hNotifyEvent           = hNotify;
    cfg.interleaveFn           = &InterleavePcmS32_Sse2;
    cfg.channelBuffers[0][0]   = ch0[0];
    cfg.channelBuffers[0][1]   = ch0[1];
    cfg.channelBuffers[1][0]   = ch1[0];
    cfg.channelBuffers[1][1]   = ch1[1];
    cfg.callbacks.bufferSwitch = &MockCuT11BufferSwitch;

    MmcssAudioThread worker;
    NUDDC_ASSERT_TRUE(worker.Start(cfg));

    /* Wait for InitRunLoopCold to populate NotifyThreshold == wmLow.lowWaterMark and arm WAITING */
    const uint64_t tInit = GetTickCount64();
    while ((ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold) != wmLow.lowWaterMark ||
            (ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags) & NUDDC_PROD_FLAG_WAITING) == 0U) &&
           (GetTickCount64() - tInit) < 2000ULL) {
        Sleep(1U);
    }
    NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold), wmLow.lowWaterMark);
    NUDDC_EXPECT_GE(ctx.callbacks.load(std::memory_order_acquire), 1ULL);

    /*
     * Stress loop: race live tuning step-up (4xQ2 -> 16xQ4) and step-down (16xQ4 -> 4xQ2)
     * against the armed Dekker wait while advancing SubmittedFrameIndex / ReadFrameIndex
     * with exact kernel Dekker protocol (MemoryBarrier -> read ProducerFlags & NotifyThreshold).
     */
    uint64_t consumed    = 0ULL;
    uint32_t gen         = 1U;
    uint32_t highSeenCnt = 0U;
    uint32_t lowSeenCnt  = 0U;

    for (uint32_t round = 0U; round < 32U; ++round) {
        const bool     stepUp = ((round & 1U) == 0U);
        const uint32_t newUrb = stepUp ? 16U : 4U;
        const uint32_t newQ   = stepUp ? 4U  : 2U;
        const uint32_t expLwm = stepUp ? wmHigh.lowWaterMark : wmLow.lowWaterMark;

        ShmStoreRelease32(&shm.hdr->Consumer.ActiveUrbMs, newUrb);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveQueueCount, newQ);
        ShmStoreRelease32(&shm.hdr->Consumer.ActiveTuningGen, ++gen);
        /* Wake worker so SyncLiveTuningCold runs (both refill and post-Dekker paths exercised) */
        SetEvent(hNotify);

        const uint64_t prevCb = ctx.callbacks.load(std::memory_order_acquire);
        const uint64_t tStart = GetTickCount64();
        bool converged = false;

        while ((GetTickCount64() - tStart) < 1500ULL) {
            const uint64_t wIdx = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
            if (wIdx > consumed) {
                const uint64_t step = ((wIdx - consumed) >= 192ULL) ? 192ULL : (wIdx - consumed);
                consumed += step;
                ShmStoreRelease64(&shm.hdr->Consumer.SubmittedFrameIndex, consumed);
                ShmStoreRelease64(&shm.hdr->Consumer.ReadFrameIndex, consumed);
                /* Kernel Dekker full barrier before checking WAITING + NotifyThreshold */
                std::atomic_thread_fence(std::memory_order_seq_cst);
                const uint32_t pFlags = ShmLoadAcquire32(&shm.hdr->Producer.ProducerFlags);
                if ((pFlags & NUDDC_PROD_FLAG_WAITING) != 0U) {
                    const uint64_t wAfter = ShmLoadAcquire64(&shm.hdr->Producer.WriteFrameIndex);
                    const uint64_t fill   = (wAfter >= consumed) ? (wAfter - consumed) : 0ULL;
                    const uint32_t lwm    = ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold);
                    if (fill <= static_cast<uint64_t>(lwm)) {
                        SetEvent(hNotify);
                    }
                }
            }
            const uint32_t curLwm = ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold);
            if (curLwm == expLwm && ctx.callbacks.load(std::memory_order_acquire) > prevCb) {
                converged = true;
                break;
            }
            SwitchToThread();
        }

        NUDDC_EXPECT_TRUE(converged);
        if (stepUp) {
            ++highSeenCnt;
        } else {
            ++lowSeenCnt;
        }
    }

    NUDDC_EXPECT_EQ(highSeenCnt, 16U);
    NUDDC_EXPECT_EQ(lowSeenCnt, 16U);
    NUDDC_EXPECT_EQ(ShmLoadAcquire32(&shm.hdr->Producer.NotifyThreshold), wmLow.lowWaterMark);

    worker.Stop();
    g_cuT11Ctx = nullptr;
    CloseHandle(hNotify);
}

NUDDC_TEST_MAIN("test_asio_core")
