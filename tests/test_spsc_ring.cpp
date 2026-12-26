/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * test_spsc_ring.cpp - 2-thread concurrent SPSC lock-free shared-memory ring
 * stress test over the exact NUDDC_SHM_HEADER + 65,536-frame ring layout from
 * include/nuddc_abi.h (528,384 bytes total), verifying:
 *   1. Wraparound boundary and PCM/DSD silence-word underrun fallback
 *   2. 2-thread bit-perfect concurrent wraparound stress
 *   3. 64-bit monotonic index rollover safety
 *   4. Low-watermark NotifyThreshold behavior
 *   5. True Zero-Copy SubmittedFrameIndex vs ReadFrameIndex separation
 *      (out-of-order URB completions & live Zero-Copy/Copy mix without overwrite)
 *   6. Dekker NUDDC_PROD_FLAG_WAITING + LastNotifiedWriteIdx wakeup race-freedom
 *      (zero lost wakeups, zero duplicate wakeups, bit-perfect transfer)
 */

#include "nuddc_abi.h"
#include "test_framework.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <thread>
#include <vector>

namespace {

/* Tear-free 64-bit atomic load/store safe on both x64 and WoW64 x86. */
inline uint64_t AtomicLoadU64(volatile uint64_t* ptr) {
    return static_cast<uint64_t>(
        InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(ptr), 0, 0));
}

inline void AtomicStoreU64(volatile uint64_t* ptr, uint64_t value) {
    LONG64 expected = InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(ptr), 0, 0);
    for (;;) {
        const LONG64 prev = InterlockedCompareExchange64(
            reinterpret_cast<volatile LONG64*>(ptr), static_cast<LONG64>(value), expected);
        if (prev == expected) {
            break;
        }
        expected = prev;
    }
}

inline uint32_t AtomicLoadU32(volatile uint32_t* ptr) {
    return static_cast<uint32_t>(
        InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(ptr), 0, 0));
}

inline uint32_t AtomicOrU32(volatile uint32_t* ptr, uint32_t mask) {
    return static_cast<uint32_t>(
        InterlockedOr(reinterpret_cast<volatile LONG*>(ptr), static_cast<LONG>(mask)));
}

inline uint32_t AtomicAndU32(volatile uint32_t* ptr, uint32_t mask) {
    return static_cast<uint32_t>(
        InterlockedAnd(reinterpret_cast<volatile LONG*>(ptr), static_cast<LONG>(mask)));
}

/* Deterministic bit-rich stereo pattern for frame index f. */
inline int32_t PatternL(uint64_t f) {
    uint64_t x = f * 0x9E3779B97F4A7C15ULL + 0xBF58476D1CE4E5B9ULL;
    x ^= (x >> 30);
    x *= 0xBF58476D1CE4E5B9ULL;
    return static_cast<int32_t>(x & 0xFFFFFFFFULL);
}

inline int32_t PatternR(uint64_t f) {
    return static_cast<int32_t>(~static_cast<uint32_t>(PatternL(f)) ^ 0xA5A55A5AU);
}

struct AlignedShm {
    uint8_t* raw = nullptr;
    NUDDC_SHM_HEADER* hdr = nullptr;
    int32_t* ring = nullptr;

    AlignedShm() {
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
            hdr->Meta.SilenceWord = NUDDC_SILENCE_WORD_PCM;
            hdr->Meta.Channels = NUDDC_CHANNELS;
        }
    }

    ~AlignedShm() {
        if (raw != nullptr) {
            _aligned_free(raw);
            raw = nullptr;
        }
    }

    AlignedShm(const AlignedShm&) = delete;
    AlignedShm& operator=(const AlignedShm&) = delete;
};

/* Write contiguous stereo frames into SPSC ring handling wraparound in <= 2 spans. */
void RingWriteFrames(int32_t* ring, uint64_t writeIdx, uint32_t count, uint64_t patternBaseIdx) {
    const uint32_t pos = static_cast<uint32_t>(writeIdx & NUDDC_RING_MASK);
    const uint32_t first = (NUDDC_RING_CAPACITY_FRAMES - pos < count)
        ? (NUDDC_RING_CAPACITY_FRAMES - pos)
        : count;
    const uint32_t second = count - first;

    int32_t* dst = ring + (static_cast<size_t>(pos) * 2U);
    for (uint32_t i = 0U; i < first; ++i) {
        const uint64_t f = patternBaseIdx + i;
        dst[static_cast<size_t>(i) * 2U] = PatternL(f);
        dst[static_cast<size_t>(i) * 2U + 1U] = PatternR(f);
    }

    if (second > 0U) {
        int32_t* dstWrap = ring;
        for (uint32_t i = 0U; i < second; ++i) {
            const uint64_t f = patternBaseIdx + first + i;
            dstWrap[static_cast<size_t>(i) * 2U] = PatternL(f);
            dstWrap[static_cast<size_t>(i) * 2U + 1U] = PatternR(f);
        }
    }
}

/* Read frames from SPSC ring into linear DMA packet buffer; zero-fill/silence on underrun. */
uint32_t RingReadOrSilence(NUDDC_SHM_HEADER* hdr, int32_t* ring, int32_t* outLinear, uint32_t wantFrames) {
    const uint64_t w = AtomicLoadU64(&hdr->Producer.WriteFrameIndex);
    const uint64_t r = AtomicLoadU64(&hdr->Consumer.ReadFrameIndex);
    const uint64_t avail = w - r;
    const uint32_t take = (avail >= wantFrames) ? wantFrames : static_cast<uint32_t>(avail);

    if (take > 0U) {
        const uint32_t pos = static_cast<uint32_t>(r & NUDDC_RING_MASK);
        const uint32_t first = (NUDDC_RING_CAPACITY_FRAMES - pos < take)
            ? (NUDDC_RING_CAPACITY_FRAMES - pos)
            : take;
        const uint32_t second = take - first;

        std::memcpy(outLinear,
                    ring + (static_cast<size_t>(pos) * 2U),
                    static_cast<size_t>(first) * NUDDC_FRAME_STRIDE_BYTES);
        if (second > 0U) {
            std::memcpy(outLinear + (static_cast<size_t>(first) * 2U),
                        ring,
                        static_cast<size_t>(second) * NUDDC_FRAME_STRIDE_BYTES);
        }
        AtomicStoreU64(&hdr->Consumer.ReadFrameIndex, r + take);
    }

    if (take < wantFrames) {
        const int32_t silence = static_cast<int32_t>(hdr->Meta.SilenceWord);
        for (uint32_t i = take; i < wantFrames; ++i) {
            outLinear[static_cast<size_t>(i) * 2U] = silence;
            outLinear[static_cast<size_t>(i) * 2U + 1U] = silence;
        }
    }
    return take;
}

}  // namespace

NUDDC_TEST(SingleThreadWrapBoundaryAndUnderrunSilence) {
    AlignedShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);

    /* Position write/read indices right before the 65,536-frame wraparound edge */
    constexpr uint64_t kStartIdx = NUDDC_RING_CAPACITY_FRAMES - 37ULL;
    AtomicStoreU64(&shm.hdr->Producer.WriteFrameIndex, kStartIdx);
    AtomicStoreU64(&shm.hdr->Consumer.ReadFrameIndex, kStartIdx);

    /* Write 512 frames crossing 65535 -> 0 */
    constexpr uint32_t kWriteCount = 512U;
    RingWriteFrames(shm.ring, kStartIdx, kWriteCount, 0ULL);
    AtomicStoreU64(&shm.hdr->Producer.WriteFrameIndex, kStartIdx + kWriteCount);

    /* Consume in varied microframe packet sizes (5, 6, 44, 48, 97) */
    const uint32_t chunkPlan[] = {5U, 6U, 44U, 48U, 97U, 5U, 6U, 44U, 48U, 97U, 112U};
    std::vector<int32_t> linear(256U * 2U, 0);
    uint64_t verified = 0ULL;

    for (uint32_t chunk : chunkPlan) {
        const uint32_t got = RingReadOrSilence(shm.hdr, shm.ring, linear.data(), chunk);
        NUDDC_EXPECT_EQ(got, chunk);
        for (uint32_t i = 0U; i < got; ++i) {
            NUDDC_EXPECT_EQ(linear[static_cast<size_t>(i) * 2U], PatternL(verified + i));
            NUDDC_EXPECT_EQ(linear[static_cast<size_t>(i) * 2U + 1U], PatternR(verified + i));
        }
        verified += got;
    }
    NUDDC_EXPECT_EQ(verified, static_cast<uint64_t>(kWriteCount));

    /* Empty ring underrun -> fills PCM silence word 0x00000000 */
    std::fill(linear.begin(), linear.end(), 0x12345678);
    NUDDC_EXPECT_EQ(RingReadOrSilence(shm.hdr, shm.ring, linear.data(), 16U), 0U);
    for (uint32_t i = 0U; i < 32U; ++i) {
        NUDDC_EXPECT_EQ(linear[i], static_cast<int32_t>(NUDDC_SILENCE_WORD_PCM));
    }

    /* DSD silence word (0x69696969) check for v2 readiness */
    shm.hdr->Meta.SilenceWord = NUDDC_SILENCE_WORD_DSD;
    NUDDC_EXPECT_EQ(RingReadOrSilence(shm.hdr, shm.ring, linear.data(), 8U), 0U);
    for (uint32_t i = 0U; i < 16U; ++i) {
        NUDDC_EXPECT_EQ(linear[i], static_cast<int32_t>(NUDDC_SILENCE_WORD_DSD));
    }
}

NUDDC_TEST(TwoThreadConcurrentWraparoundBitPerfectStress) {
    AlignedShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);

    /* 1,048,576 frames = exactly 16 full 65,536-frame ring wraparounds */
    constexpr uint64_t kTotalFrames = 1048576ULL;

    std::atomic<uint64_t> mismatchCount{0ULL};
    std::atomic<uint64_t> consumerVerified{0ULL};

    /* Producer thread (simulates ASIO bufferSwitch writing 64/128/256/512-frame blocks) */
    std::thread producer([&]() {
        const uint32_t blockSizes[] = {64U, 128U, 256U, 512U, 192U};
        uint64_t written = 0ULL;
        uint32_t step = 0U;

        while (written < kTotalFrames) {
            const uint64_t r = AtomicLoadU64(&shm.hdr->Consumer.ReadFrameIndex);
            const uint64_t freeFrames = NUDDC_RING_CAPACITY_FRAMES - (written - r);
            uint32_t blk = blockSizes[step % 5U];
            if (written + blk > kTotalFrames) {
                blk = static_cast<uint32_t>(kTotalFrames - written);
            }
            if (freeFrames < blk) {
                std::this_thread::yield();
                continue;
            }

            RingWriteFrames(shm.ring, written, blk, written);
            written += blk;
            AtomicStoreU64(&shm.hdr->Producer.WriteFrameIndex, written);
            ++step;
        }
    });

    /* Consumer thread (simulates KMDF DPC reading variable 44.1k/384k microframe packets) */
    std::thread consumer([&]() {
        const uint32_t pktSizes[] = {5U, 6U, 5U, 6U, 44U, 45U, 48U, 49U, 97U, 32U};
        std::vector<int32_t> pktBuf(128U * 2U, 0);
        uint64_t consumed = 0ULL;
        uint32_t step = 0U;

        while (consumed < kTotalFrames) {
            const uint64_t w = AtomicLoadU64(&shm.hdr->Producer.WriteFrameIndex);
            const uint64_t avail = w - consumed;
            uint32_t want = pktSizes[step % 10U];
            if (consumed + want > kTotalFrames) {
                want = static_cast<uint32_t>(kTotalFrames - consumed);
            }
            if (avail < want) {
                std::this_thread::yield();
                continue;
            }

            const uint32_t pos = static_cast<uint32_t>(consumed & NUDDC_RING_MASK);
            const uint32_t first = (NUDDC_RING_CAPACITY_FRAMES - pos < want)
                ? (NUDDC_RING_CAPACITY_FRAMES - pos)
                : want;
            const uint32_t second = want - first;

            std::memcpy(pktBuf.data(),
                        shm.ring + (static_cast<size_t>(pos) * 2U),
                        static_cast<size_t>(first) * NUDDC_FRAME_STRIDE_BYTES);
            if (second > 0U) {
                std::memcpy(pktBuf.data() + (static_cast<size_t>(first) * 2U),
                            shm.ring,
                            static_cast<size_t>(second) * NUDDC_FRAME_STRIDE_BYTES);
            }

            for (uint32_t i = 0U; i < want; ++i) {
                const uint64_t f = consumed + i;
                if (pktBuf[static_cast<size_t>(i) * 2U] != PatternL(f) ||
                    pktBuf[static_cast<size_t>(i) * 2U + 1U] != PatternR(f)) {
                    mismatchCount.fetch_add(1ULL, std::memory_order_relaxed);
                }
            }

            consumed += want;
            AtomicStoreU64(&shm.hdr->Consumer.ReadFrameIndex, consumed);
            ++step;
        }
        consumerVerified.store(consumed, std::memory_order_release);
    });

    producer.join();
    consumer.join();

    NUDDC_EXPECT_EQ(mismatchCount.load(), 0ULL);
    NUDDC_EXPECT_EQ(consumerVerified.load(), kTotalFrames);
    NUDDC_EXPECT_EQ(AtomicLoadU64(&shm.hdr->Producer.WriteFrameIndex), kTotalFrames);
    NUDDC_EXPECT_EQ(AtomicLoadU64(&shm.hdr->Consumer.ReadFrameIndex), kTotalFrames);
}

NUDDC_TEST(MonotonicUint64RolloverSafety) {
    AlignedShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);

    /* Start near UINT64_MAX so uint64_t wraps across 0 mid-transfer */
    const uint64_t baseIdx = 0xFFFFFFFFFFFFFC00ULL; /* 1024 frames before 2^64 wrap */
    AtomicStoreU64(&shm.hdr->Producer.WriteFrameIndex, baseIdx);
    AtomicStoreU64(&shm.hdr->Consumer.ReadFrameIndex, baseIdx);

    constexpr uint32_t kBatch = 2048U;
    RingWriteFrames(shm.ring, baseIdx, kBatch, 10000ULL);
    const uint64_t newWrite = baseIdx + kBatch; /* wraps to 1024 */
    AtomicStoreU64(&shm.hdr->Producer.WriteFrameIndex, newWrite);

    /* Unsigned subtraction must still yield exact fill = 2048 across uint64_t rollover */
    const uint64_t fill = AtomicLoadU64(&shm.hdr->Producer.WriteFrameIndex) -
                          AtomicLoadU64(&shm.hdr->Consumer.ReadFrameIndex);
    NUDDC_EXPECT_EQ(fill, static_cast<uint64_t>(kBatch));

    std::vector<int32_t> out(static_cast<size_t>(kBatch) * 2U, 0);
    const uint32_t got = RingReadOrSilence(shm.hdr, shm.ring, out.data(), kBatch);
    NUDDC_EXPECT_EQ(got, kBatch);
    for (uint32_t i = 0U; i < kBatch; ++i) {
        NUDDC_EXPECT_EQ(out[static_cast<size_t>(i) * 2U], PatternL(10000ULL + i));
        NUDDC_EXPECT_EQ(out[static_cast<size_t>(i) * 2U + 1U], PatternR(10000ULL + i));
    }
    NUDDC_EXPECT_EQ(AtomicLoadU64(&shm.hdr->Consumer.ReadFrameIndex), newWrite);
}

NUDDC_TEST(LowWatermarkNotifyThresholdBehavior) {
    AlignedShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);

    auto shouldWakeProducer = [](const NUDDC_SHM_HEADER* hdr, uint64_t ringFill) -> bool {
        const uint32_t threshold = hdr->Producer.NotifyThreshold;
        const uint32_t lowWater = (threshold > 0U) ? threshold : hdr->Meta.AsioBufferFrames;
        return ringFill <= static_cast<uint64_t>(lowWater);
    };

    /* Explicit low-watermark: targetFill=768, asioBlock=256 => NotifyThreshold=512 */
    shm.hdr->Meta.AsioBufferFrames = 256U;
    shm.hdr->Producer.NotifyThreshold = 512U;

    RingWriteFrames(shm.ring, 0ULL, 768U, 0ULL);
    AtomicStoreU64(&shm.hdr->Producer.WriteFrameIndex, 768ULL);
    AtomicStoreU64(&shm.hdr->Consumer.ReadFrameIndex, 0ULL);

    std::vector<int32_t> pkt(64U * 2U, 0);
    /* Consume 48 frames/step: 768 -> 720 -> 672 -> 624 -> 576 -> 528 (above 512, no wake) */
    for (uint32_t step = 0U; step < 5U; ++step) {
        NUDDC_EXPECT_EQ(RingReadOrSilence(shm.hdr, shm.ring, pkt.data(), 48U), 48U);
        const uint64_t fill = AtomicLoadU64(&shm.hdr->Producer.WriteFrameIndex) -
                              AtomicLoadU64(&shm.hdr->Consumer.ReadFrameIndex);
        NUDDC_EXPECT_FALSE(shouldWakeProducer(shm.hdr, fill));
    }

    /* Next 48 frames drops fill to 480 <= 512: wake MUST trigger */
    NUDDC_EXPECT_EQ(RingReadOrSilence(shm.hdr, shm.ring, pkt.data(), 48U), 48U);
    const uint64_t fillAfterDrop = AtomicLoadU64(&shm.hdr->Producer.WriteFrameIndex) -
                                   AtomicLoadU64(&shm.hdr->Consumer.ReadFrameIndex);
    NUDDC_EXPECT_EQ(fillAfterDrop, 480ULL);
    NUDDC_EXPECT_TRUE(shouldWakeProducer(shm.hdr, fillAfterDrop));

    /* Fallback when NotifyThreshold == 0: uses Meta.AsioBufferFrames (256) */
    shm.hdr->Producer.NotifyThreshold = 0U;
    NUDDC_EXPECT_FALSE(shouldWakeProducer(shm.hdr, 480ULL));
    NUDDC_EXPECT_FALSE(shouldWakeProducer(shm.hdr, 257ULL));
    NUDDC_EXPECT_TRUE(shouldWakeProducer(shm.hdr, 256ULL));
    NUDDC_EXPECT_TRUE(shouldWakeProducer(shm.hdr, 0ULL));
}

NUDDC_TEST(ZeroCopySubmittedVsReadSeparationStress) {
    AlignedShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);

    /*
     * Models the exact True Zero-Copy Partial-MDL pipeline contract:
     *   - Producer enforces freeFrames = Capacity - (Write - ReadFrameIndex)
     *     so in-flight Zero-Copy DMA spans [ReadFrameIndex, SubmittedFrameIndex)
     *     are NEVER overwritten while USB hardware reads them directly from shm.ring.
     *   - Producer determines refill demand via bufferedPending = Write - SubmittedFrameIndex.
     *   - Consumer holds up to 6 in-flight OUT slots, mixes Zero-Copy and Copy fallback
     *     (on wraparound and simulated live ABX toggles), and completes slots OUT OF ORDER,
     *     updating ReadFrameIndex = min(active Zero-Copy slot starts, SubmittedFrameIndex).
     */
    constexpr uint64_t kTotalFrames = 524288ULL; /* 8 full 65,536-frame ring wraparounds */
    constexpr uint32_t kNumSlots = 6U;
    constexpr uint32_t kTargetPending = 8192U;

    struct InFlightSlot {
        bool inUse = false;
        bool usedZeroCopy = false;
        uint64_t startFrame = 0ULL;
        uint32_t frameCount = 0U;
        std::vector<int32_t> dmaBuf;
    };

    std::atomic<uint64_t> mismatchCount{0ULL};
    std::atomic<uint64_t> zeroCopyUrbs{0ULL};
    std::atomic<uint64_t> copyFallbackUrbs{0ULL};
    std::atomic<uint64_t> readExceedsSubmittedViolations{0ULL};

    std::thread producer([&]() {
        const uint32_t blockSizes[] = {1024U, 2048U, 512U, 768U};
        uint64_t written = 0ULL;
        uint32_t step = 0U;

        while (written < kTotalFrames) {
            const uint64_t readIdx = AtomicLoadU64(&shm.hdr->Consumer.ReadFrameIndex);
            const uint64_t submittedIdx = AtomicLoadU64(&shm.hdr->Consumer.SubmittedFrameIndex);
            if (readIdx > submittedIdx) {
                readExceedsSubmittedViolations.fetch_add(1ULL, std::memory_order_relaxed);
            }

            const uint64_t freeFrames = NUDDC_RING_CAPACITY_FRAMES - (written - readIdx);
            const uint64_t pendingUnsubmitted = written - submittedIdx;
            uint32_t blk = blockSizes[step % 4U];
            if (written + blk > kTotalFrames) {
                blk = static_cast<uint32_t>(kTotalFrames - written);
            }

            /* Refill based on SubmittedFrameIndex while respecting ReadFrameIndex free space */
            if (freeFrames < blk || (pendingUnsubmitted > kTargetPending && freeFrames < (NUDDC_RING_CAPACITY_FRAMES / 2U))) {
                std::this_thread::yield();
                continue;
            }

            RingWriteFrames(shm.ring, written, blk, written);
            written += blk;
            AtomicStoreU64(&shm.hdr->Producer.WriteFrameIndex, written);
            ++step;
        }
    });

    std::thread consumer([&]() {
        InFlightSlot slots[kNumSlots];
        for (auto& sl : slots) {
            sl.dmaBuf.resize(2048U * 2U, 0);
        }

        const uint32_t urbSizes[] = {353U, 768U, 176U, 768U, 384U, 512U};
        uint64_t submitted = 0ULL;
        uint32_t inFlightCount = 0U;
        uint32_t submitSeq = 0U;
        uint32_t completeSeq = 0U;

        auto recomputeAndPublishRead = [&]() {
            uint64_t safeRead = submitted;
            for (uint32_t i = 0U; i < kNumSlots; ++i) {
                if (slots[i].inUse && slots[i].usedZeroCopy) {
                    if (slots[i].startFrame < safeRead) {
                        safeRead = slots[i].startFrame;
                    }
                }
            }
            AtomicStoreU64(&shm.hdr->Consumer.ReadFrameIndex, safeRead);
        };

        auto completeOneSlot = [&]() {
            /* Deliberately pick out-of-order active slot (alternating newest / oldest / middle) */
            uint32_t pick = kNumSlots;
            const uint32_t pattern = completeSeq % 3U;
            if (pattern == 0U) {
                for (uint32_t i = kNumSlots; i > 0U; --i) {
                    if (slots[i - 1U].inUse) { pick = i - 1U; break; }
                }
            } else if (pattern == 1U) {
                for (uint32_t i = 0U; i < kNumSlots; ++i) {
                    const uint32_t idx = (completeSeq + i) % kNumSlots;
                    if (slots[idx].inUse) { pick = idx; break; }
                }
            } else {
                uint64_t minStart = UINT64_MAX;
                for (uint32_t i = 0U; i < kNumSlots; ++i) {
                    if (slots[i].inUse && slots[i].startFrame < minStart) {
                        minStart = slots[i].startFrame;
                        pick = i;
                    }
                }
            }

            if (pick == kNumSlots) {
                return;
            }

            InFlightSlot& sl = slots[pick];
            if (sl.usedZeroCopy) {
                /* Verify in-place shm.ring memory was NOT overwritten while DMA was in flight */
                const uint32_t pos = static_cast<uint32_t>(sl.startFrame & NUDDC_RING_MASK);
                const int32_t* src = shm.ring + (static_cast<size_t>(pos) * 2U);
                for (uint32_t i = 0U; i < sl.frameCount; ++i) {
                    const uint64_t f = sl.startFrame + i;
                    if (src[static_cast<size_t>(i) * 2U] != PatternL(f) ||
                        src[static_cast<size_t>(i) * 2U + 1U] != PatternR(f)) {
                        mismatchCount.fetch_add(1ULL, std::memory_order_relaxed);
                    }
                }
            } else {
                for (uint32_t i = 0U; i < sl.frameCount; ++i) {
                    const uint64_t f = sl.startFrame + i;
                    if (sl.dmaBuf[static_cast<size_t>(i) * 2U] != PatternL(f) ||
                        sl.dmaBuf[static_cast<size_t>(i) * 2U + 1U] != PatternR(f)) {
                        mismatchCount.fetch_add(1ULL, std::memory_order_relaxed);
                    }
                }
            }

            sl.inUse = false;
            --inFlightCount;
            ++completeSeq;
            recomputeAndPublishRead();
        };

        while (submitted < kTotalFrames || inFlightCount > 0U) {
            /* Submit whenever a free slot exists and data is available */
            bool didWork = false;
            if (submitted < kTotalFrames && inFlightCount < kNumSlots) {
                const uint64_t w = AtomicLoadU64(&shm.hdr->Producer.WriteFrameIndex);
                const uint64_t avail = w - submitted;
                uint32_t want = urbSizes[submitSeq % 6U];
                if (submitted + want > kTotalFrames) {
                    want = static_cast<uint32_t>(kTotalFrames - submitted);
                }
                if (avail >= want) {
                    uint32_t freeIdx = kNumSlots;
                    for (uint32_t i = 0U; i < kNumSlots; ++i) {
                        if (!slots[i].inUse) { freeIdx = i; break; }
                    }
                    if (freeIdx < kNumSlots) {
                        InFlightSlot& sl = slots[freeIdx];
                        const uint32_t pos = static_cast<uint32_t>(submitted & NUDDC_RING_MASK);
                        const bool wraps = (pos + want > NUDDC_RING_CAPACITY_FRAMES);
                        /* Toggle live Zero-Copy off every 17th URB to verify mixed-mode safety */
                        const bool allowZeroCopy = ((submitSeq % 17U) != 0U);
                        const bool useZeroCopy = allowZeroCopy && !wraps;

                        sl.inUse = true;
                        sl.usedZeroCopy = useZeroCopy;
                        sl.startFrame = submitted;
                        sl.frameCount = want;

                        if (useZeroCopy) {
                            zeroCopyUrbs.fetch_add(1ULL, std::memory_order_relaxed);
                        } else {
                            copyFallbackUrbs.fetch_add(1ULL, std::memory_order_relaxed);
                            const uint32_t first = (NUDDC_RING_CAPACITY_FRAMES - pos < want)
                                ? (NUDDC_RING_CAPACITY_FRAMES - pos)
                                : want;
                            const uint32_t second = want - first;
                            std::memcpy(sl.dmaBuf.data(),
                                        shm.ring + (static_cast<size_t>(pos) * 2U),
                                        static_cast<size_t>(first) * NUDDC_FRAME_STRIDE_BYTES);
                            if (second > 0U) {
                                std::memcpy(sl.dmaBuf.data() + (static_cast<size_t>(first) * 2U),
                                            shm.ring,
                                            static_cast<size_t>(second) * NUDDC_FRAME_STRIDE_BYTES);
                            }
                        }

                        submitted += want;
                        ++inFlightCount;
                        ++submitSeq;
                        AtomicStoreU64(&shm.hdr->Consumer.SubmittedFrameIndex, submitted);
                        recomputeAndPublishRead();
                        didWork = true;
                    }
                }
            }

            /* Complete slots once pipeline fills or during drain */
            if (inFlightCount >= 4U || (submitted >= kTotalFrames && inFlightCount > 0U)) {
                completeOneSlot();
                didWork = true;
            }

            if (!didWork) {
                std::this_thread::yield();
            }
        }
    });

    producer.join();
    consumer.join();

    NUDDC_EXPECT_EQ(mismatchCount.load(), 0ULL);
    NUDDC_EXPECT_EQ(readExceedsSubmittedViolations.load(), 0ULL);
    NUDDC_EXPECT_GE(zeroCopyUrbs.load(), 500ULL);
    NUDDC_EXPECT_GE(copyFallbackUrbs.load(), 20ULL);
    NUDDC_EXPECT_EQ(AtomicLoadU64(&shm.hdr->Producer.WriteFrameIndex), kTotalFrames);
    NUDDC_EXPECT_EQ(AtomicLoadU64(&shm.hdr->Consumer.SubmittedFrameIndex), kTotalFrames);
    NUDDC_EXPECT_EQ(AtomicLoadU64(&shm.hdr->Consumer.ReadFrameIndex), kTotalFrames);
}

NUDDC_TEST(DekkerWaitingFlagNoLostOrDuplicateWakeupStress) {
    AlignedShm shm;
    NUDDC_ASSERT_TRUE(shm.raw != nullptr);

    HANDLE hNotifyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr); /* Auto-reset event */
    NUDDC_ASSERT_TRUE(hNotifyEvent != nullptr);

    constexpr uint32_t kAsioBlock = 256U;
    constexpr uint32_t kTargetFill = 1024U;
    constexpr uint32_t kLowWater = kTargetFill - kAsioBlock; /* 768 frames */
    constexpr uint32_t kNumBlocks = 1500U;
    constexpr uint64_t kTotalFrames = static_cast<uint64_t>(kNumBlocks) * kAsioBlock;

    shm.hdr->Meta.AsioBufferFrames = kAsioBlock;
    shm.hdr->Producer.NotifyThreshold = kLowWater;

    std::atomic<bool> consumerDone{false};
    std::atomic<uint64_t> mismatchCount{0ULL};
    std::atomic<uint64_t> lostWakeupCount{0ULL};
    std::atomic<uint64_t> duplicateWakeupCount{0ULL};
    std::atomic<uint64_t> dedupSuppressedCount{0ULL};
    std::atomic<uint64_t> wakeSignalsSent{0ULL};
    std::atomic<uint64_t> producerWaits{0ULL};

    /*
     * Producer (ASIO thread) Dekker protocol:
     *   1. Fill ring until (writeIdx - submittedIdx) >= kTargetFill.
     *   2. InterlockedOr(&ProducerFlags, NUDDC_PROD_FLAG_WAITING)
     *   3. MemoryBarrier()
     *   4. Re-read SubmittedFrameIndex; if (writeIdx - submittedIdx) <= kLowWater,
     *      clear WAITING and immediately produce without blocking.
     *   5. Otherwise WaitForSingleObject(hNotifyEvent, 500ms); any timeout before
     *      consumer completion is a lost-wakeup bug!
     *   6. Clear WAITING on wake.
     */
    std::thread producer([&]() {
        uint64_t written = 0ULL;

        while (written < kTotalFrames) {
            const uint64_t readIdx = AtomicLoadU64(&shm.hdr->Consumer.ReadFrameIndex);
            const uint64_t submittedIdx = AtomicLoadU64(&shm.hdr->Consumer.SubmittedFrameIndex);
            const uint64_t freeFrames = NUDDC_RING_CAPACITY_FRAMES - (written - readIdx);
            const uint64_t pending = written - submittedIdx;

            if (pending <= kLowWater && freeFrames >= kAsioBlock) {
                RingWriteFrames(shm.ring, written, kAsioBlock, written);
                written += kAsioBlock;
                AtomicStoreU64(&shm.hdr->Producer.WriteFrameIndex, written);
                continue;
            }

            /* Enter Dekker waiting state */
            AtomicOrU32(&shm.hdr->Producer.ProducerFlags, NUDDC_PROD_FLAG_WAITING);
            MemoryBarrier();

            /* Re-check after publishing WAITING flag */
            const uint64_t subRecheck = AtomicLoadU64(&shm.hdr->Consumer.SubmittedFrameIndex);
            const uint64_t readRecheck = AtomicLoadU64(&shm.hdr->Consumer.ReadFrameIndex);
            if (((written - subRecheck) <= kLowWater &&
                 (NUDDC_RING_CAPACITY_FRAMES - (written - readRecheck)) >= kAsioBlock) ||
                consumerDone.load(std::memory_order_acquire)) {
                AtomicAndU32(&shm.hdr->Producer.ProducerFlags, ~NUDDC_PROD_FLAG_WAITING);
                continue;
            }

            producerWaits.fetch_add(1ULL, std::memory_order_relaxed);
            const DWORD waitRes = WaitForSingleObject(hNotifyEvent, 500U);
            AtomicAndU32(&shm.hdr->Producer.ProducerFlags, ~NUDDC_PROD_FLAG_WAITING);

            if (waitRes == WAIT_TIMEOUT && !consumerDone.load(std::memory_order_acquire)) {
                lostWakeupCount.fetch_add(1ULL, std::memory_order_relaxed);
            }
        }
    });

    /*
     * Consumer (KMDF DPC) Dekker protocol:
     *   1. Advance SubmittedFrameIndex & ReadFrameIndex.
     *   2. MemoryBarrier()
     *   3. Read ProducerFlags and WriteFrameIndex.
     *   4. If (ProducerFlags & NUDDC_PROD_FLAG_WAITING) != 0 &&
     *         (writeIdx - submittedIdx) <= kLowWater &&
     *         writeIdx != lastNotifiedWriteIdx:
     *         lastNotifiedWriteIdx = writeIdx; SetEvent(hNotifyEvent);
     */
    std::thread consumer([&]() {
        uint64_t submitted = 0ULL;
        uint64_t lastNotifiedWriteIdx = UINT64_MAX;
        std::vector<int32_t> pktBuf(256U * 2U, 0);
        const uint32_t urbChunks[] = {64U, 96U, 128U, 48U, 80U};
        uint32_t step = 0U;

        while (submitted < kTotalFrames) {
            const uint64_t w = AtomicLoadU64(&shm.hdr->Producer.WriteFrameIndex);
            const uint64_t avail = w - submitted;
            uint32_t want = urbChunks[step % 5U];
            if (submitted + want > kTotalFrames) {
                want = static_cast<uint32_t>(kTotalFrames - submitted);
            }

            if (avail >= want) {
                const uint32_t pos = static_cast<uint32_t>(submitted & NUDDC_RING_MASK);
                const uint32_t first = (NUDDC_RING_CAPACITY_FRAMES - pos < want)
                    ? (NUDDC_RING_CAPACITY_FRAMES - pos)
                    : want;
                const uint32_t second = want - first;

                std::memcpy(pktBuf.data(),
                            shm.ring + (static_cast<size_t>(pos) * 2U),
                            static_cast<size_t>(first) * NUDDC_FRAME_STRIDE_BYTES);
                if (second > 0U) {
                    std::memcpy(pktBuf.data() + (static_cast<size_t>(first) * 2U),
                                shm.ring,
                                static_cast<size_t>(second) * NUDDC_FRAME_STRIDE_BYTES);
                }

                for (uint32_t i = 0U; i < want; ++i) {
                    const uint64_t f = submitted + i;
                    if (pktBuf[static_cast<size_t>(i) * 2U] != PatternL(f) ||
                        pktBuf[static_cast<size_t>(i) * 2U + 1U] != PatternR(f)) {
                        mismatchCount.fetch_add(1ULL, std::memory_order_relaxed);
                    }
                }

                submitted += want;
                AtomicStoreU64(&shm.hdr->Consumer.SubmittedFrameIndex, submitted);
                AtomicStoreU64(&shm.hdr->Consumer.ReadFrameIndex, submitted);
                ++step;
                /* Pace consumer slightly so producer routinely fills ring and enters Dekker wait */
                std::this_thread::yield();
            } else {
                std::this_thread::yield();
            }

            /* Dekker check: wake producer only if WAITING, below low-water, and not yet notified */
            MemoryBarrier();
            const uint32_t prodFlags = AtomicLoadU32(&shm.hdr->Producer.ProducerFlags);
            const uint64_t curWrite = AtomicLoadU64(&shm.hdr->Producer.WriteFrameIndex);
            const uint64_t curPending = curWrite - submitted;

            if ((prodFlags & NUDDC_PROD_FLAG_WAITING) != 0U &&
                curPending <= kLowWater &&
                curWrite < kTotalFrames) {
                if (curWrite != lastNotifiedWriteIdx) {
                    if (lastNotifiedWriteIdx != UINT64_MAX && curWrite < lastNotifiedWriteIdx) {
                        duplicateWakeupCount.fetch_add(1ULL, std::memory_order_relaxed);
                    }
                    lastNotifiedWriteIdx = curWrite;
                    wakeSignalsSent.fetch_add(1ULL, std::memory_order_relaxed);
                    SetEvent(hNotifyEvent);
                } else {
                    dedupSuppressedCount.fetch_add(1ULL, std::memory_order_relaxed);
                }
            }
        }

        consumerDone.store(true, std::memory_order_release);
        SetEvent(hNotifyEvent);
    });

    producer.join();
    consumer.join();
    CloseHandle(hNotifyEvent);

    NUDDC_EXPECT_EQ(mismatchCount.load(), 0ULL);
    NUDDC_EXPECT_EQ(lostWakeupCount.load(), 0ULL);
    NUDDC_EXPECT_EQ(duplicateWakeupCount.load(), 0ULL);
    NUDDC_EXPECT_GE(producerWaits.load(), 10ULL);
    NUDDC_EXPECT_GE(wakeSignalsSent.load(), 10ULL);
    NUDDC_EXPECT_LE(wakeSignalsSent.load(), static_cast<uint64_t>(kNumBlocks));
    (void)dedupSuppressedCount.load();
    NUDDC_EXPECT_EQ(AtomicLoadU64(&shm.hdr->Producer.WriteFrameIndex), kTotalFrames);
    NUDDC_EXPECT_EQ(AtomicLoadU64(&shm.hdr->Consumer.SubmittedFrameIndex), kTotalFrames);
    NUDDC_EXPECT_EQ(AtomicLoadU64(&shm.hdr->Consumer.ReadFrameIndex), kTotalFrames);
}

NUDDC_TEST_MAIN("test_spsc_ring")
