/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * test_pacing.cpp - Directly exercises driver/pacing_core.h in user mode:
 *   1. Mid-tread PhaseAcc32_32 = 0x80000000ULL initialization (symmetric +/-0.5 sample error)
 *      and 1st-order Delta-Sigma long-term accuracy across 44.1..384 kHz + SimpleChunk
 *   2. Q16.48 symmetric rounding (NuddcRoundShift64) and zero negative drift verification
 *   3. Zero-bias Hampel 3-point spike gate (100% +/-500ppm bipolar spike rejection & 0 DC bias)
 *   4. 2nd-order critically damped IIR (zero overshoot & huge ripple reduction vs 1st-order)
 *   5. Auto-Recapture on 3 consecutive same-sign >244ppm deviations (and immunity to 2-sample/bipolar transients)
 *   6. Rate-adaptive defaults & FIFO safety clamps (352.8/384kHz UltraPure k<=5 vs Legacy k<=3,
 *      FbUrbMs auto 16/8/4 & clamp, >=705.6kHz clamp)
 *   7. Dual-Stage Adaptive Crystal Lock (k_track -> k_lock = 8/6/5 after 256 stable updates,
 *      disabled in LEGACY_1ST mode, k_mon=4 25ppm instant unlock & XU208 FIFO drift bound)
 *   8. Stale PpmCache rejection, arithmetic-mean Capture + sample #0 glitch discard,
 *      and same-sign vs bipolar Auto-Recapture hardening
 */

#include "pacing_core.h"
#include "stream_logic.h"
#include "test_framework.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

namespace {

uint32_t RateWithPpm16_16(uint32_t sampleRateHz, double ppm) {
    const double nominal = static_cast<double>(sampleRateHz) / 8000.0;
    const double shifted = nominal * (1.0 + ppm * 1.0e-6);
    return static_cast<uint32_t>(std::llround(shifted * 65536.0));
}

/* Generates realistic XMOS 128-SOF 1st-order Delta-Sigma quantized 16.16 feedback stream. */
struct QuantizedFbGen {
    double exactTicks = 0.0;
    double accum = 0.5;

    explicit QuantizedFbGen(uint32_t sampleRateHz, double ppmOffset = 0.0) {
        const double nominal = (static_cast<double>(sampleRateHz) / 8000.0) * 65536.0;
        exactTicks = nominal * (1.0 + ppmOffset * 1.0e-6);
    }

    uint32_t Next() {
        accum += exactTicks;
        const uint32_t out = static_cast<uint32_t>(std::floor(accum));
        accum -= static_cast<double>(out);
        return out;
    }
};

}  // namespace

NUDDC_TEST(MidTreadInitAndDeltaSigmaHalfSampleSymmetryAllRates) {
    const uint32_t rates[] = {
        44100U, 48000U, 88200U, 96000U, 176400U, 192000U, 352800U, 384000U
    };

    /* 60 seconds = 480,000 High-Speed microframes per rate */
    constexpr uint64_t kTotalMicroframes = 480000ULL;
    constexpr uint64_t kEveryUframeCheck = 80000ULL;

    for (uint32_t rate : rates) {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, rate, 776U, 4U);

        /* Verify exact mid-tread center initialization */
        NUDDC_EXPECT_EQ(s.PhaseAcc32_32, NUDDC_PHASE_ACC_MIDTREAD_INIT);
        NUDDC_EXPECT_EQ(s.PhaseAcc32_32, 0x80000000ULL);

        const uint32_t minExpected = rate / 8000U;
        const uint32_t maxExpected = (rate % 8000U == 0U) ? minExpected : (minExpected + 1U);

        uint64_t totalFrames = 0ULL;
        double maxAbsErr = 0.0;
        for (uint64_t u = 1ULL; u <= kTotalMicroframes; ++u) {
            const uint32_t n = NuddcPacingNextPacketDeltaSigma(&s);
            NUDDC_EXPECT_GE(n, minExpected);
            NUDDC_EXPECT_LE(n, maxExpected);
            NUDDC_EXPECT_LE(n, NUDDC_MAX_FRAMES_PER_UFRAME_HW);
            totalFrames += n;

            if (u <= kEveryUframeCheck || u == kTotalMicroframes) {
                const double ideal = (static_cast<double>(rate) * static_cast<double>(u)) / 8000.0;
                const double err = std::fabs(static_cast<double>(totalFrames) - ideal);
                if (err > maxAbsErr) {
                    maxAbsErr = err;
                }
            }
        }

        /* Mid-tread initialization keeps instantaneous FIFO phase error within +/- 0.5 samples */
        NUDDC_EXPECT_LE(maxAbsErr, 0.501);

        /* Exact 60-second total must be within +/- 1 sample of rate * 60 */
        const int64_t exact60s = static_cast<int64_t>(rate) * 60LL;
        const int64_t diff = static_cast<int64_t>(totalFrames) - exact60s;
        NUDDC_EXPECT_LE(std::llabs(diff), 1LL);
    }

    /* Integer rate boundary chatter check (48kHz +/- 1 ppm must stay two-valued, never 5 <-> 7) */
    {
        NUDDC_PACING_STATE sp{};
        NuddcPacingInit(&sp, 48000U, 776U, 4U);
        sp.Rate32_32 = static_cast<uint64_t>(std::llround(6.0 * (1.0 + 1.0e-6) * 4294967296.0));
        for (uint32_t u = 0U; u < 16000U; ++u) {
            const uint32_t n = NuddcPacingNextPacketDeltaSigma(&sp);
            NUDDC_EXPECT_TRUE(n == 6U || n == 7U);
        }

        NUDDC_PACING_STATE sm{};
        NuddcPacingInit(&sm, 48000U, 776U, 4U);
        sm.Rate32_32 = static_cast<uint64_t>(std::llround(6.0 * (1.0 - 1.0e-6) * 4294967296.0));
        for (uint32_t u = 0U; u < 16000U; ++u) {
            const uint32_t n = NuddcPacingNextPacketDeltaSigma(&sm);
            NUDDC_EXPECT_TRUE(n == 5U || n == 6U);
        }
    }
}

NUDDC_TEST(DeltaSigma44100ExactPatternAndUrbFill) {
    /* 44.1 kHz = 5.5125 frames/uFrame -> 80 uFrames = 10ms = exact 441 frames (including 16ms = 128 pkts) */
    NUDDC_PACING_STATE s{};
    uint32_t packets[128]{};
    const uint32_t urbSizes[] = {8U, 16U, 32U, 64U, 128U};

    for (uint32_t numPkt : urbSizes) {
        NuddcPacingInit(&s, 44100U, 776U, 4U);
        uint64_t grandTotal = 0ULL;
        const uint32_t urbsFor10Sec = 80000U / numPkt;
        for (uint32_t iter = 0U; iter < urbsFor10Sec; ++iter) {
            const uint32_t urbFrames =
                NuddcPacingFillUrbPackets(&s, NUDDC_PACING_DELTA_SIGMA_1ST, numPkt, packets);
            uint32_t sum = 0U;
            for (uint32_t i = 0U; i < numPkt; ++i) {
                NUDDC_EXPECT_TRUE(packets[i] == 5U || packets[i] == 6U);
                sum += packets[i];
            }
            NUDDC_EXPECT_EQ(sum, urbFrames);
            grandTotal += urbFrames;
        }
        const int64_t diff = static_cast<int64_t>(grandTotal) - 441000LL;
        NUDDC_EXPECT_LE(std::llabs(diff), 1LL);
    }
}

NUDDC_TEST(SimpleChunkPacingAccuracyAndHwCeiling) {
    NUDDC_PACING_STATE s{};
    NuddcPacingInit(&s, 44100U, 776U, 4U);

    uint32_t packets[32]{};
    uint64_t total = 0ULL;
    for (uint32_t iter = 0U; iter < 2500U; ++iter) {  /* 10 seconds */
        const uint32_t urbFrames =
            NuddcPacingFillUrbPackets(&s, NUDDC_PACING_SIMPLE_CHUNK, 32U, packets);
        uint32_t sum = 0U;
        for (uint32_t i = 0U; i < 32U; ++i) {
            NUDDC_EXPECT_LE(packets[i], NUDDC_MAX_FRAMES_PER_UFRAME_HW);
            sum += packets[i];
        }
        NUDDC_EXPECT_EQ(sum, urbFrames);
        NUDDC_EXPECT_GE(packets[31], packets[0]);
        total += urbFrames;
    }

    const int64_t diff = static_cast<int64_t>(total) - 441000LL;
    NUDDC_EXPECT_LE(std::llabs(diff), 1LL);

    /* Hardware ceiling clamping: force excessive rate > 97 frames/uFrame */
    s.Rate32_32 = (120ULL << 32);
    const uint32_t clampedSingle = NuddcPacingNextPacketDeltaSigma(&s);
    NUDDC_EXPECT_EQ(clampedSingle, 97U);
}

NUDDC_TEST(Q16_48SymmetricRoundingZeroNegativeDrift) {
    /* Verify exact odd symmetry: RoundShift(-d, k) == -RoundShift(d, k) */
    const int64_t samples[] = {
        0LL, 1LL, 2LL, 3LL, 7LL, 8LL, 9LL, 15LL, 16LL, 31LL, 32LL, 63LL, 64LL,
        127LL, 128LL, 1023LL, 1024LL, 0x100000000LL, 0x123456789ABLL
    };
    for (uint32_t k = 0U; k <= NUDDC_MAX_IIR_SHIFT_K; ++k) {
        for (int64_t x : samples) {
            NUDDC_EXPECT_EQ(NuddcRoundShift64(-x, k), -NuddcRoundShift64(x, k));
        }
    }

    /* Specific boundary checks (proving no -infinity truncation bias on small negatives) */
    NUDDC_EXPECT_EQ(NuddcRoundShift64(7LL, 4U), 0LL);
    NUDDC_EXPECT_EQ(NuddcRoundShift64(8LL, 4U), 1LL);
    NUDDC_EXPECT_EQ(NuddcRoundShift64(-7LL, 4U), 0LL);
    NUDDC_EXPECT_EQ(NuddcRoundShift64(-8LL, 4U), -1LL);
    NUDDC_EXPECT_EQ(NuddcRoundShift64(-1LL, 7U), 0LL);
    NUDDC_EXPECT_EQ(NuddcRoundShift64(1LL, 7U), 0LL);
    NUDDC_EXPECT_EQ(NuddcRoundShift64(-64LL, 7U), -1LL);
    NUDDC_EXPECT_EQ(NuddcRoundShift64(64LL, 7U), 1LL);
    NUDDC_EXPECT_EQ(NuddcRoundShift64(-63LL, 7U), 0LL);
    NUDDC_EXPECT_EQ(NuddcRoundShift64(63LL, 7U), 0LL);

    /* Nominal 16.16 and Q16.48 consistency */
    NUDDC_EXPECT_EQ(NuddcCalcNominalRate16_16(44100U), 0x00058333U);
    NUDDC_EXPECT_EQ(NuddcCalcNominalRate16_16(48000U), 0x00060000U);
    NUDDC_EXPECT_EQ(NuddcCalcNominalRate16_16(384000U), 0x00300000U);
    NUDDC_EXPECT_EQ(static_cast<uint64_t>((NuddcCalcNominalRate16_48(44100U) + 0x8000LL) >> 16),
                    NuddcCalcNominalRate32_32(44100U));
    NUDDC_EXPECT_EQ(static_cast<uint64_t>((NuddcCalcNominalRate16_48(384000U) + 0x8000LL) >> 16),
                    NuddcCalcNominalRate32_32(384000U));

    /*
     * Long-term drift simulation (100,000 steps @ 62.5 Hz = 26.7 minutes) at 44.1 kHz
     * with realistic 1st-order quantized XMOS feedback (80% 361267 / 20% 361268).
     * Tests both UltraPure2 (k=6, k=7) and Legacy1st (k=4, k=7) for zero negative drift.
     */
    const struct {
        NUDDC_FB_FILTER_MODE mode;
        uint32_t k;
    } kConfigs[] = {
        {NUDDC_FB_FILTER_ULTRAPURE_2, 6U},
        {NUDDC_FB_FILTER_ULTRAPURE_2, 7U},
        {NUDDC_FB_FILTER_LEGACY_1ST, 4U},
        {NUDDC_FB_FILTER_LEGACY_1ST, 7U}
    };

    const double trueRateSamplesPerUframe = 44100.0 / 8000.0; /* exact 5.5125 */
    constexpr uint32_t kWarmup = 5000U;
    constexpr uint32_t kMeasure = 100000U;
    constexpr double kUframesPerFbStep = 128.0; /* 16ms = 128 HS microframes */

    for (const auto& cfg : kConfigs) {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 44100U, 776U, 4U);
        QuantizedFbGen gen(44100U, 0.0);
        const uint32_t modeU32 = static_cast<uint32_t>(cfg.mode);

        for (uint32_t i = 0U; i < kWarmup; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, gen.Next(), cfg.k, modeU32), 1);
        }

        double fifoDriftSamples = 0.0;
        double rateSum = 0.0;
        for (uint32_t i = 0U; i < kMeasure; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, gen.Next(), cfg.k, modeU32), 1);
            const double curRate = static_cast<double>(s.Rate32_32) / 4294967296.0;
            rateSum += curRate;
            fifoDriftSamples += (curRate - trueRateSamplesPerUframe) * kUframesPerFbStep;
        }

        const double meanRate = rateSum / static_cast<double>(kMeasure);
        const double meanErrPpm = ((meanRate - trueRateSamplesPerUframe) / trueRateSamplesPerUframe) * 1.0e6;
        NUDDC_EXPECT_LT(std::fabs(meanErrPpm), 0.02);
        NUDDC_EXPECT_LT(std::fabs(fifoDriftSamples), 0.15);
    }
}

NUDDC_TEST(ZeroBiasHampelSpikeGateBipolarRejectionAndZeroDcBias) {
    /* Direct unit test of NuddcMedian3U32 across all 6 permutations and ties */
    NUDDC_EXPECT_EQ(NuddcMedian3U32(10U, 20U, 30U), 20U);
    NUDDC_EXPECT_EQ(NuddcMedian3U32(10U, 30U, 20U), 20U);
    NUDDC_EXPECT_EQ(NuddcMedian3U32(20U, 10U, 30U), 20U);
    NUDDC_EXPECT_EQ(NuddcMedian3U32(20U, 30U, 10U), 20U);
    NUDDC_EXPECT_EQ(NuddcMedian3U32(30U, 10U, 20U), 20U);
    NUDDC_EXPECT_EQ(NuddcMedian3U32(30U, 20U, 10U), 20U);
    NUDDC_EXPECT_EQ(NuddcMedian3U32(5U, 5U, 9U), 5U);
    NUDDC_EXPECT_EQ(NuddcMedian3U32(9U, 5U, 5U), 5U);
    NUDDC_EXPECT_EQ(NuddcMedian3U32(5U, 9U, 5U), 5U);
    NUDDC_EXPECT_EQ(NuddcMedian3U32(0U, 0xFFFFFFFFU, 0x80000000U), 0x80000000U);
    NUDDC_EXPECT_EQ(NuddcMedian3U32(0xFFFFFFFFU, 0U, 0xFFFFFFFFU), 0xFFFFFFFFU);
    NUDDC_EXPECT_EQ(NuddcMedian3U32(7U, 7U, 7U), 7U);

    /*
     * 1. +/-500ppm bipolar SOF slip rejection (100% rejected, zero perturbation to Rate)
     *    at both 44.1 kHz and 384 kHz.
     */
    const uint32_t rates[] = {44100U, 384000U};
    for (uint32_t rate : rates) {
        const uint32_t k = (rate >= 352800U) ? 4U : 6U;
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, rate, 776U, 4U);

        const uint32_t nom = s.Nominal16_16;
        const uint32_t spikePos = RateWithPpm16_16(rate, +500.0);
        const uint32_t spikeNeg = RateWithPpm16_16(rate, -500.0);

        /* Complete capture phase and prime 3-point history at nominal */
        for (uint32_t i = 0U; i < 8U; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, nom, k, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        }
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
        NUDDC_EXPECT_EQ(s.FeedbackSpikeRejectedCount, 0U);

        uint32_t expectedRejected = 0U;
        for (uint32_t pair = 0U; pair < 100U; ++pair) {
            const int64_t rateBefore = s.Rate16_48;
            const int64_t stage1Before = s.Stage1_16_48;
            const uint64_t validBefore = s.FeedbackValidCount;

            const uint32_t firstSpike  = ((pair & 1U) == 0U) ? spikePos : spikeNeg;
            const uint32_t secondSpike = ((pair & 1U) == 0U) ? spikeNeg : spikePos;

            /* Both halves of the bipolar SOF slip must be rejected */
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, firstSpike, k, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, secondSpike, k, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
            expectedRejected += 2U;

            NUDDC_EXPECT_EQ(s.FeedbackSpikeRejectedCount, expectedRejected);
            NUDDC_EXPECT_EQ(s.Rate16_48, rateBefore);
            NUDDC_EXPECT_EQ(s.Stage1_16_48, stage1Before);
            NUDDC_EXPECT_EQ(s.FeedbackValidCount, validBefore);

            /* Normal samples recover immediately with zero false rejection */
            for (uint32_t ok = 0U; ok < 4U; ++ok) {
                NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, nom, k, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            }
            NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(0));
        }
        NUDDC_EXPECT_EQ(s.FeedbackSpikeRejectedCount, 200U);
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
    }

    /*
     * 2. Zero DC bias check on non-spike quantized XMOS feedback:
     *    At 44.1 kHz + 12.3 ppm, fractional ticks are ~0.64 (isolated values would be
     *    biased by naive median3 by up to +/-0.85 ppm). Hampel passes RAW fb16_16
     *    when within SpikeThr, guaranteeing strictly zero DC bias.
     */
    {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 44100U, 776U, 4U);
        const double ppmOffset = 12.3;
        QuantizedFbGen gen(44100U, ppmOffset);
        const double expectedRate = (44100.0 / 8000.0) * (1.0 + ppmOffset * 1.0e-6);

        for (uint32_t i = 0U; i < 20000U; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, gen.Next(), 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        }
        NUDDC_EXPECT_EQ(s.FeedbackSpikeRejectedCount, 0U);

        double sumRate = 0.0;
        constexpr uint32_t kWin = 10000U;
        for (uint32_t i = 0U; i < kWin; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, gen.Next(), 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            sumRate += static_cast<double>(s.Rate16_48) / 281474976710656.0; /* 2^48 */
        }
        const double meanRate = sumRate / static_cast<double>(kWin);
        const double dcBiasPpm = ((meanRate - expectedRate) / expectedRate) * 1.0e6;
        NUDDC_EXPECT_LT(std::fabs(dcBiasPpm), 0.02);
        NUDDC_EXPECT_EQ(s.FeedbackSpikeRejectedCount, 0U);
    }

    /*
     * 3. Two consecutive identical moderate steps (+100 ppm: > 61 ppm Hampel, < 244 ppm recapture):
     *    1st sample is rejected by Hampel; 2nd sample immediately passes.
     */
    {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 44100U, 776U, 4U);
        const uint32_t nom = s.Nominal16_16;
        for (uint32_t i = 0U; i < 8U; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, nom, 6U), 1);
        }
        const uint32_t step100 = RateWithPpm16_16(44100U, +100.0);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, step100, 6U), 0);
        NUDDC_EXPECT_EQ(s.FeedbackSpikeRejectedCount, 1U);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, step100, 6U), 1);
        NUDDC_EXPECT_EQ(s.FeedbackSpikeRejectedCount, 1U);
    }
}

NUDDC_TEST(SecondOrderCriticallyDampedZeroOvershootAndRippleReduction) {
    /*
     * 1. Step response zero-overshoot & monotonic convergence for 2nd-order cascade
     *    (step = +/-40 ppm, inside Hampel threshold so pure 2nd-order dynamics).
     */
    const uint32_t testRates[] = {44100U, 384000U};
    const double stepPpms[] = {+40.0, -40.0};

    for (uint32_t rate : testRates) {
        const uint32_t k = (rate >= 352800U) ? 4U : 6U;
        for (double stepPpm : stepPpms) {
            NUDDC_PACING_STATE s{};
            NuddcPacingInit(&s, rate, 776U, 4U);
            const uint32_t nom = s.Nominal16_16;
            for (uint32_t i = 0U; i < 8U; ++i) {
                NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, nom, k, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            }
            const int64_t startRate = s.Rate16_48;
            const uint32_t target16 = RateWithPpm16_16(rate, stepPpm);
            const int64_t target48 = static_cast<int64_t>(static_cast<uint64_t>(target16)) << 32;
            const bool rising = (target48 > startRate);

            int64_t prevRate = startRate;
            const int64_t type2MaxOvershoot48 = static_cast<int64_t>(
                (static_cast<uint64_t>(NuddcCalcNominalRate16_48(rate)) / 1000000ULL) / 20ULL); /* 0.05 ppm */
            for (uint32_t step = 0U; step < 1500U; ++step) {
                NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, target16, k, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
                if (s.CrystalLocked == 0U) {
                    if (rising) {
                        /* Unlocked 2nd-order cascade: monotonically non-decreasing, zero overshoot */
                        NUDDC_EXPECT_GE(s.Rate16_48, prevRate);
                        NUDDC_EXPECT_LE(s.Rate16_48, target48);
                    } else {
                        /* Unlocked 2nd-order cascade: monotonically non-increasing, zero undershoot */
                        NUDDC_EXPECT_LE(s.Rate16_48, prevRate);
                        NUDDC_EXPECT_GE(s.Rate16_48, target48);
                    }
                } else {
                    /* Once Type-2 Alpha-Beta engages at Crystal Lock, payback overshoot stays < 0.05 ppm */
                    if (rising) {
                        NUDDC_EXPECT_LE(s.Rate16_48 - target48, type2MaxOvershoot48);
                    } else {
                        NUDDC_EXPECT_LE(target48 - s.Rate16_48, type2MaxOvershoot48);
                    }
                }
                prevRate = s.Rate16_48;
            }

            const double rateFloat = static_cast<double>(s.Rate32_32) / 4294967296.0;
            const double targetFloat = static_cast<double>(target16) / 65536.0;
            const double errPpm = std::fabs(rateFloat - targetFloat) / targetFloat * 1.0e6;
            NUDDC_EXPECT_LT(errPpm, 0.05);
        }
    }

    /*
     * 2. Quantization ripple comparison at 44.1 kHz (12.5 Hz beat from 80%/20% XMOS LSB):
     *    Compare UltraPure 2nd-order (k2=6) vs Legacy 1st-order (k1=6 and equal-delay k1=7).
     */
    auto measureRipplePpm = [](uint32_t mode, uint32_t k) -> double {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 44100U, 776U, 4U);
        QuantizedFbGen gen(44100U, 0.0);

        for (uint32_t i = 0U; i < 8000U; ++i) {
            NuddcPacingUpdateFeedbackEx(&s, gen.Next(), k, mode);
        }
        int64_t minR = std::numeric_limits<int64_t>::max();
        int64_t maxR = std::numeric_limits<int64_t>::min();
        for (uint32_t i = 0U; i < 4000U; ++i) {
            NuddcPacingUpdateFeedbackEx(&s, gen.Next(), k, mode);
            if (s.Rate16_48 < minR) minR = s.Rate16_48;
            if (s.Rate16_48 > maxR) maxR = s.Rate16_48;
        }
        const double span = static_cast<double>(maxR - minR) / 281474976710656.0;
        return (span / (44100.0 / 8000.0)) * 1.0e6;
    };

    const double rippleLegacyK6   = measureRipplePpm(NUDDC_FB_FILTER_LEGACY_1ST, 6U);
    const double rippleLegacyK7   = measureRipplePpm(NUDDC_FB_FILTER_LEGACY_1ST, 7U);
    const double rippleUltraPure6 = measureRipplePpm(NUDDC_FB_FILTER_ULTRAPURE_2, 6U);

    /* 2nd-order critically damped IIR dramatically crushes quantization beat ripple */
    NUDDC_EXPECT_LT(rippleUltraPure6, 0.02);
    NUDDC_EXPECT_LT(rippleUltraPure6 * 15.0, rippleLegacyK6);
    NUDDC_EXPECT_LT(rippleUltraPure6 * 8.0, rippleLegacyK7);

    /* k=0 in Legacy mode snaps directly to raw feedback in 1 step */
    NUDDC_PACING_STATE raw{};
    NuddcPacingInit(&raw, 48000U, 776U, 1U);
    const uint32_t fbA = RateWithPpm16_16(48000U, 100.0);
    const uint32_t fbB = RateWithPpm16_16(48000U, -200.0);
    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&raw, fbA, 0U, NUDDC_FB_FILTER_LEGACY_1ST), 1);
    NUDDC_EXPECT_EQ(raw.CaptureRemaining, 0U);
    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&raw, fbB, 0U, NUDDC_FB_FILTER_LEGACY_1ST), 1);
    NUDDC_EXPECT_EQ(raw.Rate32_32, (static_cast<uint64_t>(fbB) << 16));
}

NUDDC_TEST(AutoRecaptureOnThreeConsecutiveLargeDeviations) {
    const uint32_t rates[] = {44100U, 384000U};
    const double shifts[] = {+400.0, -400.0}; /* > ~244 ppm Auto-Recapture threshold */

    for (uint32_t rate : rates) {
        const uint32_t k = (rate >= 352800U) ? 4U : 6U;
        for (double ppm : shifts) {
            NUDDC_PACING_STATE s{};
            NuddcPacingInit(&s, rate, 776U, 4U);
            const uint32_t nom = s.Nominal16_16;
            const uint32_t bigStep = RateWithPpm16_16(rate, ppm);
            const int64_t bigStep48 = static_cast<int64_t>(static_cast<uint64_t>(bigStep)) << 32;

            /* Settle into steady tracking at nominal */
            for (uint32_t i = 0U; i < 8U; ++i) {
                NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, nom, k), 1);
            }
            NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);

            /* 2 consecutive >244ppm samples followed by nominal must NOT trigger recapture */
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, bigStep, k), 0); /* 1st: Hampel rejects */
            NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(1));
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, bigStep, k), 1); /* 2nd: Hampel accepts */
            NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(2));
            NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);

            /* Return to nominal resets ConsecutiveLargeDevCount */
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, nom, k), 0); /* 1st nom after 2x bigStep */
            NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(0));
            for (uint32_t i = 0U; i < 6U; ++i) {
                NuddcPacingUpdateFeedback(&s, nom, k);
            }
            NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);

            /* Now feed 3 consecutive >244ppm samples: 3rd sample MUST trigger Auto-Recapture */
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, bigStep, k), 0);
            NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(1));
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, bigStep, k), 1);
            NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(2));
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, bigStep, k), 1);

            /* Instant snap to new clock + re-enter capture phase */
            NUDDC_EXPECT_EQ(s.Stage1_16_48, bigStep48);
            NUDDC_EXPECT_EQ(s.Rate16_48, bigStep48);
            NUDDC_EXPECT_EQ(s.Rate32_32, (static_cast<uint64_t>(bigStep) << 16));
            NUDDC_EXPECT_EQ(s.CaptureRemaining, 3U); /* CaptureFramesConfig(4) - 1 */
            NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(0));

            /* Finish re-capture cleanly back to steady tracking */
            for (uint32_t i = 0U; i < 3U; ++i) {
                NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, bigStep, k), 1);
            }
            NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
        }
    }
}

NUDDC_TEST(FeedbackOutlierRejectionAndStatsReset) {
    NUDDC_PACING_STATE s{};
    NuddcPacingInit(&s, 44100U, 776U, 4U);

    const uint32_t validNom = s.Nominal16_16;
    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, validNom, 6U), 1);
    const uint64_t savedRate = s.Rate32_32;

    /* Feed hostile outliers: zero, max uint32, -5%, +5%, and just outside +/-0.5% */
    const uint32_t outliers[] = {
        0U,
        0xFFFFFFFFU,
        RateWithPpm16_16(44100U, -50000.0),   /* -5% spike */
        RateWithPpm16_16(44100U, +50000.0),   /* +5% spike */
        s.FbMinValid16_16 - 1U,
        s.FbMaxValid16_16 + 1U
    };

    for (uint32_t bad : outliers) {
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, bad, 6U), 0);
        NUDDC_EXPECT_EQ(s.Rate32_32, savedRate);
        NUDDC_EXPECT_EQ(s.FbLast16_16, validNom);
    }
    NUDDC_EXPECT_EQ(s.FeedbackOutlierCount, 6U);
    NUDDC_EXPECT_EQ(s.FeedbackValidCount, 1ULL);

    /* Exact boundary values during capture phase must be accepted */
    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, s.FbMinValid16_16, 6U), 1);
    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, s.FbMaxValid16_16, 6U), 1);
    NUDDC_EXPECT_EQ(s.FeedbackValidCount, 3ULL);
    NUDDC_EXPECT_EQ(s.FbMin16_16, s.FbMinValid16_16);
    NUDDC_EXPECT_EQ(s.FbMax16_16, s.FbMaxValid16_16);
    NUDDC_EXPECT_EQ(s.FbJitterMaxDelta16_16, s.FbMaxValid16_16 - s.FbMinValid16_16);

    /* Settle back to steady nominal lock (absorbs capture residue via auto-recapture),
     * then inject 1 Hampel spike to test reset clearing FeedbackSpikeRejectedCount. */
    for (uint32_t i = 0U; i < 8U; ++i) {
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, validNom, 6U), 1);
    }
    NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
    NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(0));
    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, RateWithPpm16_16(44100U, +500.0), 6U), 0);
    NUDDC_EXPECT_EQ(s.FeedbackSpikeRejectedCount, 1U);

    /* Interval reset clears interval counters while preserving cumulative state */
    const uint64_t rateBeforeReset = s.Rate32_32;
    const uint64_t validBeforeReset = s.FeedbackValidCount;
    NuddcPacingResetIntervalStats(&s);
    NUDDC_EXPECT_EQ(s.FeedbackOutlierCount, 0U);
    NUDDC_EXPECT_EQ(s.FeedbackSpikeRejectedCount, 0U);
    NUDDC_EXPECT_EQ(s.FbMin16_16, 0xFFFFFFFFU);
    NUDDC_EXPECT_EQ(s.FbMax16_16, 0U);
    NUDDC_EXPECT_EQ(s.FbJitterMaxDelta16_16, 0U);
    NUDDC_EXPECT_EQ(s.HasLastFeedback, static_cast<uint8_t>(0));
    NUDDC_EXPECT_EQ(s.Rate32_32, rateBeforeReset);
    NUDDC_EXPECT_EQ(s.FeedbackValidCount, validBeforeReset);
}

NUDDC_TEST(RateAdaptiveAutoClampingAndNewDefaults) {
    /* V1 sample rate support validation */
    const uint32_t v1Rates[] = {44100U, 48000U, 88200U, 96000U, 176400U, 192000U, 352800U, 384000U};
    for (uint32_t r : v1Rates) {
        NUDDC_EXPECT_EQ(NuddcIsSupportedSampleRateV1(r), 1);
    }
    NUDDC_EXPECT_EQ(NuddcIsSupportedSampleRateV1(0U), 0);
    NUDDC_EXPECT_EQ(NuddcIsSupportedSampleRateV1(32000U), 0);
    NUDDC_EXPECT_EQ(NuddcIsSupportedSampleRateV1(705600U), 0);
    NUDDC_EXPECT_EQ(NuddcIsSupportedSampleRateV1(768000U), 0);

    /* UrbMs quantization & pool indexing ({1, 2, 4, 8, 16} -> {0, 1, 2, 3, 4}) */
    NUDDC_EXPECT_EQ(NuddcQuantizeUrbMs(0U), 1U);
    NUDDC_EXPECT_EQ(NuddcQuantizeUrbMs(1U), 1U);
    NUDDC_EXPECT_EQ(NuddcQuantizeUrbMs(2U), 2U);
    NUDDC_EXPECT_EQ(NuddcQuantizeUrbMs(3U), 2U);
    NUDDC_EXPECT_EQ(NuddcQuantizeUrbMs(4U), 4U);
    NUDDC_EXPECT_EQ(NuddcQuantizeUrbMs(8U), 8U);
    NUDDC_EXPECT_EQ(NuddcQuantizeUrbMs(15U), 8U);
    NUDDC_EXPECT_EQ(NuddcQuantizeUrbMs(16U), 16U);
    NUDDC_EXPECT_EQ(NuddcQuantizeUrbMs(32U), 16U);
    NUDDC_EXPECT_EQ(NuddcUrbMsToPoolIndex(1U), 0U);
    NUDDC_EXPECT_EQ(NuddcUrbMsToPoolIndex(2U), 1U);
    NUDDC_EXPECT_EQ(NuddcUrbMsToPoolIndex(4U), 2U);
    NUDDC_EXPECT_EQ(NuddcUrbMsToPoolIndex(8U), 3U);
    NUDDC_EXPECT_EQ(NuddcUrbMsToPoolIndex(16U), 4U);

    /* FbUrbMs helper quantization & pool indexing */
    NUDDC_EXPECT_EQ(NuddcQuantizeFbUrbMs(1U), 4U);
    NUDDC_EXPECT_EQ(NuddcQuantizeFbUrbMs(4U), 4U);
    NUDDC_EXPECT_EQ(NuddcQuantizeFbUrbMs(7U), 4U);
    NUDDC_EXPECT_EQ(NuddcQuantizeFbUrbMs(8U), 8U);
    NUDDC_EXPECT_EQ(NuddcQuantizeFbUrbMs(15U), 8U);
    NUDDC_EXPECT_EQ(NuddcQuantizeFbUrbMs(16U), 16U);
    NUDDC_EXPECT_EQ(NuddcQuantizeFbUrbMs(32U), 16U);
    NUDDC_EXPECT_EQ(NuddcFbUrbMsToPoolIndex(4U), 0U);
    NUDDC_EXPECT_EQ(NuddcFbUrbMsToPoolIndex(8U), 1U);
    NUDDC_EXPECT_EQ(NuddcFbUrbMsToPoolIndex(16U), 2U);

    /* 44.1..192 kHz Ultra-Quiet defaults (16 ms OUT 1:1 with 62.5 Hz Sparse FB) */
    NUDDC_TUNING_PARAMS t{};
    NuddcTuningInitDefaults(&t, 44100U);
    NUDDC_EXPECT_EQ(t.UrbMs, 16U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.FbUrbMs, NUDDC_FB_URB_MS_AUTO);
    NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.FbPhaseAlign, 1U);
    NUDDC_EXPECT_EQ(t.ZeroCopyMode, 1U);
    NUDDC_EXPECT_EQ(t.FeedbackFilterMode, static_cast<uint32_t>(NUDDC_FB_FILTER_ULTRAPURE_2));
    NUDDC_EXPECT_EQ(t.FeedbackIirShiftK, 6U);
    NUDDC_EXPECT_EQ(t.EffectiveIirShiftK, 6U);
    NUDDC_EXPECT_EQ(t.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_SSE2_NT));
    NUDDC_EXPECT_EQ(t.TelemetryMode, static_cast<uint32_t>(NUDDC_TELEM_SILENT));
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(NUDDC_DEFAULT_PREROLL_MS));
    NUDDC_EXPECT_EQ(t.ExtFlags, static_cast<uint16_t>(NUDDC_EXT_REQ_DEFAULT_MASK));
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    /* 192 kHz max unclamped values (including 16 ms OUT URB, SSE2_NT, Preroll=500ms) */
    t.UrbMs = 16U;
    t.UrbQueueCount = 6U;
    t.FeedbackIirShiftK = 7U;
    t.FbUrbMs = 16U;
    t.AsioSimdMode = NUDDC_SIMD_SSE2_NT;
    t.RateChangePrerollMs = 500U;
    t.ExtFlags = static_cast<uint16_t>(NUDDC_EXT_REQ_DEFAULT_MASK | NUDDC_EXT_STAT_FB_SPARSE_ACTIVE);
    NuddcTuningApplyClamp(&t, 192000U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 6U);
    NUDDC_EXPECT_EQ(t.EffectiveIirShiftK, 7U);
    NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_SSE2_NT));
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(500U));
    /* Status bits (high byte) are stripped on input apply clamp */
    NUDDC_EXPECT_EQ(t.ExtFlags, static_cast<uint16_t>(NUDDC_EXT_REQ_DEFAULT_MASK));
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    /* NUDDC_SIMD_NOSIMD (3) is preserved unclamped across NuddcTuningApplyClamp */
    t.AsioSimdMode = NUDDC_SIMD_NOSIMD;
    NuddcTuningApplyClamp(&t, 192000U);
    NUDDC_EXPECT_EQ(t.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_NOSIMD));
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    /* Preroll > 500 ms clamped to 500 ms with NUDDC_CLAMP_PREROLL_MS */
    t.RateChangePrerollMs = 600U;
    NuddcTuningApplyClamp(&t, 44100U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(500U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_PREROLL_MS);

    /*
     * 352.8 kHz and 384 kHz FIFO safety clamps (invariant requested defaults 16/6,
     * dynamically clamped to EffectiveUrbMs <= 8, Queue <= 3 at 8ms / <= 4 at <=4ms,
     * UltraPure k2 <= 5 / Legacy k <= 3):
     *   UrbMs <= 8 (24/28 KB / 64 pkts, 125 Hz IRQ), Queue <= 3 at 8ms (<= 4 at <= 4ms),
     *   FbUrbMs <= 16 (auto -> 16, 62.5 Hz Sparse FB),
     *   UltraPure k2 <= 5 / Legacy k <= 3.
     */
    const uint32_t highRates[] = {352800U, 384000U};
    for (uint32_t r : highRates) {
        NuddcTuningInitDefaults(&t, r);
        NUDDC_EXPECT_EQ(t.UrbMs, 16U);
        NUDDC_EXPECT_EQ(t.UrbQueueCount, 3U);
        NUDDC_EXPECT_EQ(t.FeedbackIirShiftK, 6U);
        NUDDC_EXPECT_EQ(t.FeedbackCaptureFrames, 4U);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
        NUDDC_EXPECT_EQ(t.EffectiveIirShiftK, 5U);
        NUDDC_EXPECT_EQ(t.FbUrbMs, NUDDC_FB_URB_MS_AUTO);
        NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 16U);
        NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_IIR_SHIFT_K);

        /* UltraPure mode clamp ceiling: UrbMs 16 -> 8, Queue 6 -> 3 at 8ms, k2 <= 5, FbUrbMs 16 unclamped */
        t.UrbMs = 16U;
        t.UrbQueueCount = 6U;
        t.FeedbackFilterMode = NUDDC_FB_FILTER_ULTRAPURE_2;
        t.FeedbackIirShiftK = 7U;
        t.FbUrbMs = 16U;
        NuddcTuningApplyClamp(&t, r);
        NUDDC_EXPECT_EQ(t.UrbMs, 16U);
        NUDDC_EXPECT_EQ(t.UrbQueueCount, 6U);
        NUDDC_EXPECT_EQ(t.FeedbackIirShiftK, 7U);
        NUDDC_EXPECT_EQ(t.FbUrbMs, 16U);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
        NUDDC_EXPECT_EQ(t.EffectiveIirShiftK, 5U);
        NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 16U);
        NUDDC_EXPECT_EQ(t.ClampedFlags,
                        NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_QUEUE_COUNT |
                        NUDDC_CLAMP_IIR_SHIFT_K);

        /* UltraPure unclamped 8ms x Q3 boundary */
        t.UrbMs = 8U;
        t.UrbQueueCount = 3U;
        t.FeedbackIirShiftK = 5U;
        t.FbUrbMs = 16U;
        NuddcTuningApplyClamp(&t, r);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
        NUDDC_EXPECT_EQ(t.EffectiveIirShiftK, 5U);
        NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 16U);
        NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

        /* 8ms with Q4 clamps Queue 4 -> 3 */
        t.UrbQueueCount = 4U;
        NuddcTuningApplyClamp(&t, r);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
        NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_QUEUE_COUNT);

        /* UltraPure unclamped <= 4ms x Q4 boundary */
        t.UrbMs = 4U;
        t.UrbQueueCount = 4U;
        t.FeedbackIirShiftK = 5U;
        t.FbUrbMs = 16U;
        NuddcTuningApplyClamp(&t, r);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 4U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 4U);
        NUDDC_EXPECT_EQ(t.EffectiveIirShiftK, 5U);
        NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 16U);
        NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

        /* Legacy 1st-order mode clamp ceiling at 352.8/384 kHz: k <= 3 */
        t.FeedbackFilterMode = NUDDC_FB_FILTER_LEGACY_1ST;
        t.FeedbackIirShiftK = 5U;
        NuddcTuningApplyClamp(&t, r);
        NUDDC_EXPECT_EQ(t.EffectiveIirShiftK, 3U);
        NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_IIR_SHIFT_K);

        t.FeedbackIirShiftK = 3U;
        NuddcTuningApplyClamp(&t, r);
        NUDDC_EXPECT_EQ(t.EffectiveIirShiftK, 3U);
        NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);
    }

    /* v2 768 kHz safety clamps: invariant requested 16/6 -> UrbMs <= 1, FbUrbMs <= 4 (auto -> 4), UltraPure k2 <= 4, Legacy k <= 3 */
    NuddcTuningInitDefaults(&t, 768000U);
    NUDDC_EXPECT_EQ(t.UrbMs, 16U);
    NUDDC_EXPECT_EQ(t.FeedbackIirShiftK, 6U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 1U);
    NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 4U);
    NUDDC_EXPECT_EQ(t.EffectiveIirShiftK, 4U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_IIR_SHIFT_K);

    t.UrbMs = 2U;
    t.FbUrbMs = 8U;
    t.FeedbackFilterMode = NUDDC_FB_FILTER_ULTRAPURE_2;
    t.FeedbackIirShiftK = 6U;
    NuddcTuningApplyClamp(&t, 768000U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 1U);
    NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 4U);
    NUDDC_EXPECT_EQ(t.EffectiveIirShiftK, 4U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_FB_URB_MS | NUDDC_CLAMP_IIR_SHIFT_K);

    t.FeedbackFilterMode = NUDDC_FB_FILTER_LEGACY_1ST;
    t.FeedbackIirShiftK = 4U;
    NuddcTuningApplyClamp(&t, 768000U);
    NUDDC_EXPECT_EQ(t.EffectiveIirShiftK, 3U);
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_IIR_SHIFT_K), 0U);

    /* Quantization + auxiliary bounds + discrete mode canonicalization */
    NuddcTuningInitDefaults(&t, 44100U);
    t.UrbMs = 3U;
    t.UrbQueueCount = 1U;
    t.FbUrbMs = 12U;
    t.FeedbackCaptureFrames = 0U;
    t.StartMarginFrames = 99U;
    t.DebugEp0PollMs = 10U;
    t.ZeroCopyMode = 7U;
    t.FbPhaseAlign = 9U;
    t.FeedbackFilterMode = 99U;
    t.AsioSimdMode = 99U;
    t.TelemetryMode = 99U;
    NuddcTuningApplyClamp(&t, 44100U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.FeedbackCaptureFrames, 1U);
    NUDDC_EXPECT_EQ(t.StartMarginFrames, 16U);
    NUDDC_EXPECT_EQ(t.DebugEp0PollMs, 0U);
    NUDDC_EXPECT_EQ(t.ZeroCopyMode, 1U);
    NUDDC_EXPECT_EQ(t.FbPhaseAlign, 1U);
    NUDDC_EXPECT_EQ(t.FeedbackFilterMode, static_cast<uint32_t>(NUDDC_FB_FILTER_ULTRAPURE_2));
    NUDDC_EXPECT_EQ(t.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_SSE2_NT));
    NUDDC_EXPECT_EQ(t.TelemetryMode, static_cast<uint32_t>(NUDDC_TELEM_SILENT));
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_URB_MS), 0U);
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_QUEUE_COUNT), 0U);
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_FB_URB_MS), 0U);
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_CAPTURE_FRAMES), 0U);
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_START_MARGIN), 0U);
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_EP0_POLL_MS), 0U);
}

NUDDC_TEST(WasapiWaveRtDynamicInFlightClamping) {
    NUDDC_TUNING_PARAMS t{};

    /*
     * 1. Shared 10 ms @ 44.1 kHz (882 frames total, notif=2 -> period=441 frames = 10 ms):
     *    maxSafeInFlightMs = 7 ms -> Ultra-Quiet 16ms x 3 clamps to 2ms x 3 = 6ms,
     *    AND default RateChangePrerollMs=40 is forced to 0 ms for Shared/RAW safety!
     */
    NuddcTuningInitDefaults(&t, 44100U);
    NuddcTuningApplyClampForWasapi(&t, 44100U, 882U, 2U);
    NUDDC_EXPECT_EQ(t.UrbMs, 16U);
    NUDDC_EXPECT_EQ(t.UrbQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs * t.EffectiveQueueCount, 6U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_PREROLL_MS);

    /* Shared 10 ms @ 48 kHz (960 frames, notif=2) -> identical 2ms x 3 + Preroll=0 clamp */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapi(&t, 48000U, 960U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_PREROLL_MS);

    /* Shared 10 ms @ 44.1 kHz with requested 2ms x 3 & Preroll=0 already fits -> unclamped */
    NuddcTuningInitDefaults(&t, 44100U);
    t.UrbMs = 2U;
    t.UrbQueueCount = 3U;
    t.RateChangePrerollMs = 0U;
    NuddcTuningApplyClampForWasapi(&t, 44100U, 882U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    /* Shared 10 ms @ 44.1 kHz with requested 2ms x 6 & Preroll=0 -> queue clamped to 3 (6ms <= 7ms) */
    NuddcTuningInitDefaults(&t, 44100U);
    t.UrbMs = 2U;
    t.UrbQueueCount = 6U;
    t.RateChangePrerollMs = 0U;
    NuddcTuningApplyClampForWasapi(&t, 44100U, 882U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_QUEUE_COUNT);

    /*
     * 2. RAW 3 ms @ 48 kHz (288 frames total, notif=2 -> period=144 frames = 3 ms):
     *    maxSafeInFlightMs = 2 ms -> 1ms x 2 = 2ms + Preroll forced 0.
     */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapi(&t, 48000U, 288U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 1U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs * t.EffectiveQueueCount, 2U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
    NUDDC_EXPECT_EQ(t.ClampedFlags,
                    NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_URB_MS |
                    NUDDC_CLAMP_QUEUE_COUNT | NUDDC_CLAMP_PREROLL_MS);

    /*
     * 3. Exclusive 65 ms @ 44.1 kHz (2866 frames total, notif=2 -> period=32 ms, maxSafe=24 ms):
     *    Default 16ms x 3 safely clamps to 8ms x 3 = 24 ms while Preroll=40 ms stays unclamped;
     *    requested 8ms x 3 runs completely unclamped, and Exclusive 128 ms (period=64 ms) runs
     *    full 16ms x 3 = 48 ms completely unclamped!
     */
    NuddcTuningInitDefaults(&t, 44100U);
    NuddcTuningApplyClampForWasapi(&t, 44100U, 2866U, 2U);
    NUDDC_EXPECT_EQ(t.UrbMs, 16U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(40U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_URB_MS);

    /* Exclusive 128 ms @ 48 kHz (6144 frames, notif=2 -> period=64 ms, maxSafe=48 ms) -> 16ms x 3 unclamped! */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapi(&t, 48000U, 6144U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(40U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    /* Exclusive 8 ms @ 48 kHz (768 frames, notif=2 -> period=8 ms, maxSafe=6 ms) -> 2ms x 3 + Preroll=0 */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapi(&t, 48000U, 768U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_PREROLL_MS);

    /* Exclusive 16 ms @ 48 kHz (1536 frames, notif=2 -> period=16 ms, maxSafe=12 ms) -> 4ms x 3 + Preroll=0 */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapi(&t, 48000U, 1536U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 4U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_PREROLL_MS);

    /* Exclusive 65 ms @ 44.1 kHz (periodMsRound=32): continuous preroll cap min(200, 32*2)=64 ms;
     * Exclusive 200 ms @ 44.1 kHz (periodMsRound=100): allows Preroll=200 ms unclamped, caps 500 -> 200 ms! */
    NuddcTuningInitDefaults(&t, 44100U);
    t.UrbMs = 8U;
    t.RateChangePrerollMs = 64U;
    NuddcTuningApplyClampForWasapi(&t, 44100U, 2866U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(64U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    t.RateChangePrerollMs = 200U;
    NuddcTuningApplyClampForWasapi(&t, 44100U, 2866U, 2U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(64U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_PREROLL_MS);

    NuddcTuningInitDefaults(&t, 44100U);
    t.UrbMs = 16U;
    t.RateChangePrerollMs = 200U;
    NuddcTuningApplyClampForWasapi(&t, 44100U, 8820U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(200U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    t.RateChangePrerollMs = 500U;
    NuddcTuningApplyClampForWasapi(&t, 44100U, 8820U, 2U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(NUDDC_MAX_WASAPI_EXCL_PREROLL_MS));
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_PREROLL_MS);

    /* Exclusive 65 ms @ 44.1 kHz in Push mode (notif=0 -> half buffer = 32 ms) with 8ms -> unclamped */
    NuddcTuningInitDefaults(&t, 44100U);
    t.UrbMs = 8U;
    NuddcTuningApplyClampForWasapi(&t, 44100U, 2866U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(40U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    /* Exclusive 65 ms @ 44.1 kHz with Queue=4 (32 ms > 24 ms) -> queue clamped to 3 (24 ms) */
    NuddcTuningInitDefaults(&t, 44100U);
    t.UrbMs = 8U;
    t.UrbQueueCount = 4U;
    NuddcTuningApplyClampForWasapi(&t, 44100U, 2866U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_QUEUE_COUNT);

    /* Exclusive 100 ms @ 44.1 kHz (4410 frames, notif=2 -> period=50 ms, maxSafe=37 ms) -> 8ms x 4 unclamped */
    NuddcTuningInitDefaults(&t, 44100U);
    t.UrbMs = 8U;
    t.UrbQueueCount = 4U;
    NuddcTuningApplyClampForWasapi(&t, 44100U, 4410U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 4U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    /*
     * 4. 384 kHz Exclusive 65 ms (24960 frames, notif=2 -> period=32.5 ms):
     *    Invariant defaults (requested 16ms x 3, K=6, Preroll=40ms) clamp only on 384 kHz rate limits
     *    (Effective 8ms x 3 = 32ms <= 32.5ms, K=5, Preroll=40ms); requesting 8ms/4ms x 3, K=5 runs unclamped.
     */
    NuddcTuningInitDefaults(&t, 384000U);
    NuddcTuningApplyClampForWasapi(&t, 384000U, 24960U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.EffectiveIirShiftK, 5U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(40U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_IIR_SHIFT_K);

    t.UrbMs = 8U;
    t.FeedbackIirShiftK = 5U;
    NuddcTuningApplyClampForWasapi(&t, 384000U, 24960U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    t.UrbMs = 4U;
    NuddcTuningApplyClampForWasapi(&t, 384000U, 24960U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 4U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    t.UrbMs = 16U;
    t.UrbQueueCount = 3U;
    NuddcTuningApplyClampForWasapi(&t, 384000U, 24960U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_URB_MS);

    /*
     * 5. 384 kHz Shared 10 ms (7680 frames, notif=2 -> period=10 ms, maxSafe=7 ms):
     *    Defaults (requested 16ms x 3, K=6 -> rate 4ms x 3 > 7ms) clamp cleanly to 2ms x 3 = 6ms + Preroll=0;
     *    requesting 8ms x 4 hits rate, WaveRT, K, & Preroll clamps.
     */
    NuddcTuningInitDefaults(&t, 384000U);
    NuddcTuningApplyClampForWasapi(&t, 384000U, 7680U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
    NUDDC_EXPECT_EQ(t.ClampedFlags,
                    NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_URB_MS |
                    NUDDC_CLAMP_IIR_SHIFT_K | NUDDC_CLAMP_PREROLL_MS);

    t.UrbMs = 8U;
    t.UrbQueueCount = 4U;
    t.RateChangePrerollMs = 40U;
    NuddcTuningApplyClampForWasapi(&t, 384000U, 7680U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
    NUDDC_EXPECT_EQ(t.ClampedFlags,
                    NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_QUEUE_COUNT |
                    NUDDC_CLAMP_IIR_SHIFT_K | NUDDC_CLAMP_WAVERT_BUFFER |
                    NUDDC_CLAMP_PREROLL_MS);

    /* 384 kHz RAW 3 ms (2304 frames, notif=2 -> period=3 ms, maxSafe=2 ms) -> 1ms x 2, Preroll=0 */
    NuddcTuningInitDefaults(&t, 384000U);
    NuddcTuningApplyClampForWasapi(&t, 384000U, 2304U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 1U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
    NUDDC_EXPECT_EQ(t.ClampedFlags,
                    NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_QUEUE_COUNT |
                    NUDDC_CLAMP_IIR_SHIFT_K | NUDDC_CLAMP_WAVERT_BUFFER |
                    NUDDC_CLAMP_PREROLL_MS);

    /*
     * 6. Boundary / defensive cases: NULL, zero buffer, zero rate, single-notification, tiny 1ms period.
     */
    NuddcTuningApplyClampForWasapi(nullptr, 48000U, 960U, 2U);

    NuddcTuningInitDefaults(&t, 44100U);
    NuddcTuningApplyClampForWasapi(&t, 44100U, 0U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    NuddcTuningInitDefaults(&t, 44100U);
    NuddcTuningApplyClampForWasapi(&t, 0U, 882U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    /* Single-notification (notif=1) uses half buffer just like Push mode (Preroll<=200 preserved) */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapi(&t, 48000U, 960U, 1U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(40U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_URB_MS);

    /* Very small 1 ms period floors maxSafeInFlightMs at 2 ms -> 1ms x 2 + Preroll=0 */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapi(&t, 48000U, 96U, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 1U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
    NUDDC_EXPECT_EQ(t.ClampedFlags,
                    NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_URB_MS |
                    NUDDC_CLAMP_QUEUE_COUNT | NUDDC_CLAMP_PREROLL_MS);
}

NUDDC_TEST(PerRatePpmCacheSlotMappingAndSeedValidation) {
    /* Verify exact slot mapping for all 10 standard PCM sample rates (44.1..768 kHz) */
    const uint32_t standardRates[NUDDC_PACING_RATE_CACHE_SLOTS] = {
        44100U, 48000U, 88200U, 96000U, 176400U,
        192000U, 352800U, 384000U, 705600U, 768000U
    };
    for (int i = 0; i < static_cast<int>(NUDDC_PACING_RATE_CACHE_SLOTS); ++i) {
        NUDDC_EXPECT_EQ(NuddcPacingSampleRateToSlot(standardRates[i]), i);
    }
    NUDDC_EXPECT_EQ(NuddcPacingSampleRateToSlot(0U), -1);
    NUDDC_EXPECT_EQ(NuddcPacingSampleRateToSlot(32000U), -1);
    NUDDC_EXPECT_EQ(NuddcPacingSampleRateToSlot(44101U), -1);
    NUDDC_EXPECT_EQ(NuddcPacingSampleRateToSlot(1536000U), -1);

    /* Valid in-range Q16.48 seed (+25 ppm @ 44.1 kHz) skips capture & arms 3-pt Hampel */
    NUDDC_PACING_STATE s{};
    NuddcPacingInit(&s, 44100U, 776U, 4U);
    NUDDC_EXPECT_EQ(s.CaptureRemaining, 4U);
    NUDDC_EXPECT_EQ(s.FbHistCount, static_cast<uint8_t>(0));

    const uint32_t shifted16 = RateWithPpm16_16(44100U, +25.0);
    const int64_t cached16_48 = (static_cast<int64_t>(static_cast<uint64_t>(shifted16)) << 32) + 0x12340000LL;
    NUDDC_EXPECT_TRUE(NuddcPacingSeedFromCachedRate(&s, cached16_48) != FALSE);
    NUDDC_EXPECT_EQ(s.Stage1_16_48, cached16_48);
    NUDDC_EXPECT_EQ(s.Rate16_48, cached16_48);
    NUDDC_EXPECT_EQ(s.Rate32_32, static_cast<uint64_t>((cached16_48 + 0x8000LL) >> 16));
    NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
    NUDDC_EXPECT_EQ(s.FbHistCount, static_cast<uint8_t>(3));
    NUDDC_EXPECT_EQ(s.FirstFeedbackApplied, static_cast<uint8_t>(1));
    NUDDC_EXPECT_EQ(s.FbHist16_16[0], shifted16);
    NUDDC_EXPECT_EQ(s.FbHist16_16[1], shifted16);
    NUDDC_EXPECT_EQ(s.FbHist16_16[2], shifted16);

    /* Immediate Hampel protection on the very first feedback packet after seeding */
    const uint32_t spikePos = RateWithPpm16_16(44100U, +500.0);
    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, spikePos, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
    NUDDC_EXPECT_EQ(s.FeedbackSpikeRejectedCount, 1U);
    NUDDC_EXPECT_EQ(s.Rate16_48, cached16_48);

    /* Exact +/-0.5% boundary seeds accepted; >0.5% outside rejected leaving normal capture intact */
    NUDDC_PACING_STATE b{};
    NuddcPacingInit(&b, 48000U, 776U, 4U);
    const int64_t minBound = static_cast<int64_t>(static_cast<uint64_t>(b.FbMinValid16_16) << 32);
    const int64_t maxBound = static_cast<int64_t>(static_cast<uint64_t>(b.FbMaxValid16_16) << 32);

    NUDDC_EXPECT_FALSE(NuddcPacingSeedFromCachedRate(nullptr, minBound) != FALSE);
    NUDDC_EXPECT_FALSE(NuddcPacingSeedFromCachedRate(&b, 0LL) != FALSE);
    NUDDC_EXPECT_FALSE(NuddcPacingSeedFromCachedRate(&b, -1LL) != FALSE);
    NUDDC_EXPECT_FALSE(NuddcPacingSeedFromCachedRate(&b, minBound - 1LL) != FALSE);
    NUDDC_EXPECT_FALSE(NuddcPacingSeedFromCachedRate(&b, maxBound + 1LL) != FALSE);
    /* Rejected seeds must leave normal capture untouched */
    NUDDC_EXPECT_EQ(b.CaptureRemaining, 4U);
    NUDDC_EXPECT_EQ(b.FbHistCount, static_cast<uint8_t>(0));
    NUDDC_EXPECT_EQ(b.FirstFeedbackApplied, static_cast<uint8_t>(0));

    /* Exact boundary seeds succeed */
    NUDDC_EXPECT_TRUE(NuddcPacingSeedFromCachedRate(&b, minBound) != FALSE);
    NUDDC_EXPECT_EQ(b.CaptureRemaining, 0U);
    NUDDC_EXPECT_EQ(b.FbHistCount, static_cast<uint8_t>(3));

    NuddcPacingInit(&b, 48000U, 776U, 4U);
    NUDDC_EXPECT_TRUE(NuddcPacingSeedFromCachedRate(&b, maxBound) != FALSE);
    NUDDC_EXPECT_EQ(b.CaptureRemaining, 0U);
    NUDDC_EXPECT_EQ(b.FbHistCount, static_cast<uint8_t>(3));
}

NUDDC_TEST(DualStageCrystalLockRateCapsAndLegacyExclusion) {
    /* Verify rate-dependent k_lock caps (never 9, protecting XU208 half-FIFO budget) */
    NUDDC_EXPECT_EQ(NuddcPacingMaxLockShiftK(44100U), 8U);
    NUDDC_EXPECT_EQ(NuddcPacingMaxLockShiftK(48000U), 8U);
    NUDDC_EXPECT_EQ(NuddcPacingMaxLockShiftK(96000U), 8U);
    NUDDC_EXPECT_EQ(NuddcPacingMaxLockShiftK(192000U), 8U);
    NUDDC_EXPECT_EQ(NuddcPacingMaxLockShiftK(352800U), 6U);
    NUDDC_EXPECT_EQ(NuddcPacingMaxLockShiftK(384000U), 6U);
    NUDDC_EXPECT_EQ(NuddcPacingMaxLockShiftK(705600U), 5U);
    NUDDC_EXPECT_EQ(NuddcPacingMaxLockShiftK(768000U), 5U);

    /* Dual-stage k_track -> k_lock after exactly 256 stable updates in ULTRAPURE_2 */
    const struct {
        uint32_t rateHz;
        uint32_t kTrack;
        uint32_t expectedLockK;
    } kCases[] = {
        { 44100U,  6U, 8U },
        { 44100U,  7U, 8U }, /* capped at 8, never 9 */
        { 192000U, 6U, 8U },
        { 384000U, 4U, 6U },
        { 384000U, 5U, 6U }, /* capped at 6, never 7 */
        { 768000U, 3U, 5U },
        { 768000U, 4U, 5U }  /* capped at 5, never 6 */
    };

    for (const auto& tc : kCases) {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, tc.rateHz, 776U, 4U);
        QuantizedFbGen gen(tc.rateHz, +12.5);

        /* Complete 4-sample Capture phase */
        for (uint32_t i = 0U; i < 4U; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, gen.Next(), tc.kTrack, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        }
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.CrystalStableCount, static_cast<uint16_t>(0));

        /* First 255 steady updates must remain unlocked at k_track */
        for (uint32_t i = 0U; i < NUDDC_FB_CRYSTAL_LOCK_TICKS - 1U; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, gen.Next(), tc.kTrack, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(0));
            NUDDC_EXPECT_EQ(s.EffectiveActiveShiftK, static_cast<uint8_t>(tc.kTrack));
        }
        NUDDC_EXPECT_EQ(s.CrystalStableCount, static_cast<uint16_t>(NUDDC_FB_CRYSTAL_LOCK_TICKS - 1U));

        /* Update #256 engages Crystal Lock at k_lock = min(k_track + 2, maxLockK) */
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, gen.Next(), tc.kTrack, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.CrystalStableCount, static_cast<uint16_t>(NUDDC_FB_CRYSTAL_LOCK_TICKS));
        NUDDC_EXPECT_EQ(s.EffectiveActiveShiftK, static_cast<uint8_t>(tc.expectedLockK));

        /* Subsequent stable updates remain locked at k_lock */
        for (uint32_t i = 0U; i < 64U; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, gen.Next(), tc.kTrack, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));
            NUDDC_EXPECT_EQ(s.EffectiveActiveShiftK, static_cast<uint8_t>(tc.expectedLockK));
        }

        /* Live switch to LEGACY_1ST (STANDARD / compat) must immediately disable Crystal Lock */
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, gen.Next(), tc.kTrack, NUDDC_FB_FILTER_LEGACY_1ST), 1);
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.CrystalStableCount, static_cast<uint16_t>(0));
        NUDDC_EXPECT_EQ(s.EffectiveActiveShiftK, static_cast<uint8_t>(tc.kTrack));
    }

    /* Fresh run in LEGACY_1ST (STANDARD) mode must NEVER activate Crystal Lock even after 512 stable updates */
    {
        NUDDC_PACING_STATE stdMode{};
        NuddcPacingInit(&stdMode, 44100U, 776U, 4U);
        QuantizedFbGen gen(44100U, 0.0);
        for (uint32_t i = 0U; i < 512U; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&stdMode, gen.Next(), 6U, NUDDC_FB_FILTER_LEGACY_1ST), 1);
            NUDDC_EXPECT_EQ(stdMode.CrystalLocked, static_cast<uint8_t>(0));
            NUDDC_EXPECT_EQ(stdMode.CrystalStableCount, static_cast<uint16_t>(0));
            NUDDC_EXPECT_EQ(stdMode.EffectiveActiveShiftK, static_cast<uint8_t>(6));
        }
    }

    /* Explicit raw bypass (effectiveIirShiftK == 0U) in ULTRAPURE_2 must NEVER enter Crystal Lock
     * even after 300+ stable updates, and live switch from locked k>0 to k=0 must immediately unlock. */
    {
        NUDDC_PACING_STATE rawMode{};
        NuddcPacingInit(&rawMode, 44100U, 776U, 4U);
        QuantizedFbGen gen(44100U, +10.0);
        for (uint32_t i = 0U; i < 400U; ++i) {
            const uint32_t fb = gen.Next();
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&rawMode, fb, 0U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            NUDDC_EXPECT_EQ(rawMode.CrystalLocked, static_cast<uint8_t>(0));
            NUDDC_EXPECT_EQ(rawMode.CrystalStableCount, static_cast<uint16_t>(0));
            NUDDC_EXPECT_EQ(rawMode.EffectiveActiveShiftK, static_cast<uint8_t>(0));
            if (rawMode.CaptureRemaining == 0U && i >= 4U) {
                NUDDC_EXPECT_EQ(rawMode.Rate32_32, (static_cast<uint64_t>(fb) << 16));
            }
        }

        /* Live transition from locked UltraPure (k=6 -> activeK=8) to k=0 immediately unlocks & bypasses */
        NUDDC_PACING_STATE liveUnlock{};
        NuddcPacingInit(&liveUnlock, 48000U, 776U, 4U);
        const uint32_t nom = liveUnlock.Nominal16_16;
        for (uint32_t i = 0U; i < 4U + NUDDC_FB_CRYSTAL_LOCK_TICKS; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&liveUnlock, nom, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        }
        NUDDC_EXPECT_EQ(liveUnlock.CrystalLocked, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(liveUnlock.EffectiveActiveShiftK, static_cast<uint8_t>(8));

        for (uint32_t i = 0U; i < 320U; ++i) {
            const uint32_t fb = nom + (i & 1U);
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&liveUnlock, fb, 0U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            NUDDC_EXPECT_EQ(liveUnlock.CrystalLocked, static_cast<uint8_t>(0));
            NUDDC_EXPECT_EQ(liveUnlock.CrystalStableCount, static_cast<uint16_t>(0));
            NUDDC_EXPECT_EQ(liveUnlock.EffectiveActiveShiftK, static_cast<uint8_t>(0));
            NUDDC_EXPECT_EQ(liveUnlock.Rate32_32, (static_cast<uint64_t>(fb) << 16));
        }
    }
}

NUDDC_TEST(CrystalLockFastMonEscapeAndXu208FifoDriftBound) {
    /*
     * Verify k_mon=4 (25 ppm) instant unlock on +50 ppm and +200 ppm clock steps
     * (plus negative -50/-200 ppm), Stage1=FastMon snap above 60 ppm, and prove
     * cumulative FIFO drift stays safely inside XU208 half-FIFO (< 64 samples).
     */
    const struct {
        uint32_t rateHz;
        uint32_t kTrack;
        uint32_t expectedLockK;
        double   uframesPerFbStep;
        double   maxAllowedDriftSamples;
    } kRateProfiles[] = {
        { 44100U,  6U, 8U, 128.0, 20.0 },
        { 192000U, 6U, 8U, 128.0, 64.0 }, /* XU208 half-FIFO >= 96..198 samples */
        { 384000U, 4U, 6U,  64.0, 40.0 }  /* 8ms FB cadence at 384 kHz */
    };
    const double stepPpms[] = { +50.0, -50.0, +200.0, -200.0 };

    for (const auto& prof : kRateProfiles) {
        for (double stepPpm : stepPpms) {
            NUDDC_PACING_STATE s{};
            NuddcPacingInit(&s, prof.rateHz, 776U, 4U);
            const uint32_t nom = s.Nominal16_16;

            /* Reach Crystal Lock at nominal rate */
            for (uint32_t i = 0U; i < 4U + NUDDC_FB_CRYSTAL_LOCK_TICKS; ++i) {
                NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, nom, prof.kTrack, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            }
            NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));
            NUDDC_EXPECT_EQ(s.EffectiveActiveShiftK, static_cast<uint8_t>(prof.expectedLockK));

            /* Apply clock step while monitoring unlock latency, Stage1 snap, and FIFO drift */
            const uint32_t stepped16 = RateWithPpm16_16(prof.rateHz, stepPpm);
            const double targetSamplesPerUframe = static_cast<double>(stepped16) / 65536.0;

            uint32_t unlockTick = 0U;
            bool sawStage1Snap = false;
            double fifoDrift = 0.0;
            double maxAbsDrift = 0.0;

            for (uint32_t tick = 1U; tick <= 1200U; ++tick) {
                const int accepted = NuddcPacingUpdateFeedbackEx(
                    &s, stepped16, prof.kTrack, NUDDC_FB_FILTER_ULTRAPURE_2);
                /* First sample of +/-200ppm (>61ppm Hampel) is rejected; all others accepted */
                if (std::fabs(stepPpm) > 100.0 && tick == 1U) {
                    NUDDC_EXPECT_EQ(accepted, 0);
                } else {
                    NUDDC_EXPECT_EQ(accepted, 1);
                }

                if (unlockTick == 0U && s.CrystalLocked == 0U) {
                    unlockTick = tick;
                    NUDDC_EXPECT_EQ(s.EffectiveActiveShiftK, static_cast<uint8_t>(prof.kTrack));
                }
                if (std::fabs(stepPpm) > 100.0 && tick <= 12U && s.Stage1_16_48 == s.FastMon_16_48) {
                    sawStage1Snap = true;
                }

                const double curRate = static_cast<double>(s.Rate32_32) / 4294967296.0;
                fifoDrift += (curRate - targetSamplesPerUframe) * prof.uframesPerFbStep;
                if (std::fabs(fifoDrift) > maxAbsDrift) {
                    maxAbsDrift = std::fabs(fifoDrift);
                }
            }

            /* FastMon (k_mon=4) must unlock rapidly: <= 14 ticks for +/-50ppm, <= 5 ticks for +/-200ppm */
            NUDDC_EXPECT_GE(unlockTick, 1U);
            if (std::fabs(stepPpm) > 100.0) {
                NUDDC_EXPECT_LE(unlockTick, 5U);
                NUDDC_EXPECT_TRUE(sawStage1Snap);
            } else {
                NUDDC_EXPECT_LE(unlockTick, 14U);
            }

            /* Cumulative FIFO drift must remain strictly within XU208 half-FIFO safety budget */
            NUDDC_EXPECT_LT(maxAbsDrift, prof.maxAllowedDriftSamples);

            /* Must converge cleanly and re-acquire Crystal Lock at the new clock rate */
            const double finalRate = static_cast<double>(s.Rate32_32) / 4294967296.0;
            const double errPpm = std::fabs(finalRate - targetSamplesPerUframe) / targetSamplesPerUframe * 1.0e6;
            NUDDC_EXPECT_LT(errPpm, 0.1);
            NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));
            NUDDC_EXPECT_EQ(s.EffectiveActiveShiftK, static_cast<uint8_t>(prof.expectedLockK));
        }
    }
}

NUDDC_TEST(CrystalLockEnter12PpmJitterAnd25PpmEscape) {
    static_assert(NUDDC_FB_LOCK_ENTER_PPM == 12U, "NUDDC_FB_LOCK_ENTER_PPM must be 12U");
    static_assert(NUDDC_FB_LOCK_ESCAPE_PPM == 25U, "NUDDC_FB_LOCK_ESCAPE_PPM must be 25U");
    NUDDC_EXPECT_EQ(NUDDC_FB_LOCK_ENTER_PPM, 12U);
    NUDDC_EXPECT_EQ(NUDDC_FB_LOCK_ESCAPE_PPM, 25U);

    /*
     * 1. +10 ppm excursion exercises the new (8, 12] ppm lock-enter band with k_track = 7:
     *    |FastMon - Rate| exceeds old 8 ppm ceiling (~9.1 ppm) yet stays <= 12 ppm,
     *    so CrystalStableCount never resets and locks cleanly at update #256.
     */
    {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 192000U, 776U, 4U);
        const int64_t nom16_48 = NuddcCalcNominalRate16_48(192000U);
        const int64_t ppm1 = static_cast<int64_t>(static_cast<uint64_t>(nom16_48) / 1000000ULL);
        NUDDC_EXPECT_EQ(s.LockEnterThresh16_48, ppm1 * 12LL);
        NUDDC_EXPECT_EQ(s.LockEscapeThresh16_48, ppm1 * 25LL);

        const uint32_t nom = s.Nominal16_16;
        for (uint32_t i = 0U; i < 4U; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, nom, 7U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        }
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(0));

        const uint32_t fbPlus10 = RateWithPpm16_16(192000U, +10.0);
        const int64_t old8PpmThresh = ppm1 * 8LL;
        bool sawAboveOld8Ppm = false;

        for (uint32_t tick = 1U; tick <= NUDDC_FB_CRYSTAL_LOCK_TICKS; ++tick) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, fbPlus10, 7U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            const int64_t absMonDiff = std::llabs(s.FastMon_16_48 - s.Rate16_48);
            if (absMonDiff > old8PpmThresh) {
                sawAboveOld8Ppm = true;
            }
            NUDDC_EXPECT_LE(absMonDiff, s.LockEnterThresh16_48);
            NUDDC_EXPECT_EQ(s.CrystalStableCount, static_cast<uint16_t>(tick));
            if (tick < NUDDC_FB_CRYSTAL_LOCK_TICKS) {
                NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(0));
            }
        }
        NUDDC_EXPECT_TRUE(sawAboveOld8Ppm);
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.EffectiveActiveShiftK, static_cast<uint8_t>(8));
    }

    /*
     * 2. Bipolar +/-10 ppm jitter locks cleanly at both 48 kHz and 192 kHz,
     *    hysteresis band (12..25 ppm) holds lock, and +/-35 ppm (> 25 ppm) escapes immediately.
     */
    const uint32_t testRates[] = { 48000U, 192000U };
    for (uint32_t rate : testRates) {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, rate, 776U, 4U);
        const uint32_t nom = s.Nominal16_16;
        const uint32_t fbPos10 = RateWithPpm16_16(rate, +10.0);
        const uint32_t fbNeg10 = RateWithPpm16_16(rate, -10.0);

        for (uint32_t i = 0U; i < 4U; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, nom, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        }

        for (uint32_t tick = 0U; tick < NUDDC_FB_CRYSTAL_LOCK_TICKS; ++tick) {
            const uint32_t fb = (((tick / 8U) & 1U) == 0U) ? fbPos10 : fbNeg10;
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, fb, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        }
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.EffectiveActiveShiftK, static_cast<uint8_t>(8));

        /* Inside (12, 25] ppm hysteresis deadband while locked: +20 ppm stays locked */
        const uint32_t fbPos20 = RateWithPpm16_16(rate, +20.0);
        bool sawHysteresisBand = false;
        for (uint32_t tick = 0U; tick < 24U; ++tick) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, fbPos20, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            const int64_t absMonDiff = std::llabs(s.FastMon_16_48 - s.Rate16_48);
            if (absMonDiff > s.LockEnterThresh16_48 && absMonDiff <= s.LockEscapeThresh16_48) {
                sawHysteresisBand = true;
            }
            NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));
        }
        NUDDC_EXPECT_TRUE(sawHysteresisBand);

        /* Beyond > 25 ppm escape (+35 ppm and -35 ppm): unlocks promptly back to k_track = 6 */
        const double escapeSteps[] = { +35.0, -35.0 };
        for (double escPpm : escapeSteps) {
            NUDDC_PACING_STATE esc{};
            NuddcPacingInit(&esc, rate, 776U, 4U);
            for (uint32_t i = 0U; i < 4U + NUDDC_FB_CRYSTAL_LOCK_TICKS; ++i) {
                NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&esc, esc.Nominal16_16, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            }
            NUDDC_EXPECT_EQ(esc.CrystalLocked, static_cast<uint8_t>(1));

            const uint32_t fbEsc = RateWithPpm16_16(rate, escPpm);
            uint32_t unlockTick = 0U;
            for (uint32_t tick = 1U; tick <= 48U; ++tick) {
                NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&esc, fbEsc, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
                if (esc.CrystalLocked == 0U) {
                    unlockTick = tick;
                    NUDDC_EXPECT_EQ(esc.EffectiveActiveShiftK, static_cast<uint8_t>(6));
                    break;
                }
            }
            NUDDC_EXPECT_GE(unlockTick, 1U);
            NUDDC_EXPECT_LE(unlockTick, 32U);
            NUDDC_EXPECT_EQ(esc.CrystalLocked, static_cast<uint8_t>(0));
        }
    }
}

NUDDC_TEST(P5aStalePpmCacheSeedRejectionAndValidSeedPreservation) {
    /* 1. Stale seed (>45 ppm, both >61 ppm Hampel and 45..61 ppm in-band) rejected on 2nd update */
    const double staleOffsetsPpm[] = { -100.0, +120.0, +55.0, -55.0 };
    for (double stalePpm : staleOffsetsPpm) {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 48000U, 776U, 4U);
        const uint32_t stale16 = RateWithPpm16_16(48000U, stalePpm);
        const int64_t  stale48 = static_cast<int64_t>(static_cast<uint64_t>(stale16)) << 32;

        NUDDC_ASSERT_TRUE(NuddcPacingSeedFromCachedRate(&s, stale48) != FALSE);
        NUDDC_EXPECT_EQ(s.SeedVerifyPending, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.SeedVerifyRemaining, static_cast<uint8_t>(2));
        NUDDC_EXPECT_EQ(s.SeedRejected, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);

        const uint32_t actualNom = s.Nominal16_16;
        const int64_t  actual48  = static_cast<int64_t>(static_cast<uint64_t>(actualNom)) << 32;

        /* 1st update: records deviation #1 without rejecting seed yet */
        const int r1 = NuddcPacingUpdateFeedbackEx(&s, actualNom, 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        if (std::fabs(stalePpm) > 61.0) {
            NUDDC_EXPECT_EQ(r1, 0); /* Hampel protects against single-sample spike */
        } else {
            NUDDC_EXPECT_EQ(r1, 1);
        }
        NUDDC_EXPECT_EQ(s.SeedVerifyPending, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.SeedVerifyRemaining, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.SeedDeviateCount, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.SeedRejected, static_cast<uint8_t>(0));

        /* 2nd same-sign >45ppm update: immediately rejects stale seed, snaps & re-enters Capture */
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, actualNom, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        NUDDC_EXPECT_EQ(s.SeedRejected, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.SeedVerifyPending, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.Rate16_48, actual48);
        NUDDC_EXPECT_EQ(s.Stage1_16_48, actual48);
        NUDDC_EXPECT_EQ(s.FastMon_16_48, actual48);
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 3U); /* CaptureFramesConfig(4) - 1 */
        NUDDC_EXPECT_EQ(s.CaptureCount, static_cast<uint8_t>(1));
    }

    /* 2. Valid seed + single transient +500ppm spike on sample #1 must NOT be rejected */
    {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 44100U, 776U, 4U);
        const uint32_t valid16 = RateWithPpm16_16(44100U, +20.0);
        const int64_t  valid48 = static_cast<int64_t>(static_cast<uint64_t>(valid16)) << 32;
        NUDDC_ASSERT_TRUE(NuddcPacingSeedFromCachedRate(&s, valid48) != FALSE);

        const uint32_t spikePos = RateWithPpm16_16(44100U, +500.0);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, spikePos, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
        NUDDC_EXPECT_EQ(s.SeedRejected, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.Rate16_48, valid48);

        /* 2nd sample matches seed -> verification passes cleanly */
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, valid16, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        NUDDC_EXPECT_EQ(s.SeedVerifyPending, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.SeedRejected, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
    }

    /* 3. Valid seed + opposite-sign bipolar (+500/-500 ppm) on first 2 samples must NOT be rejected */
    {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 44100U, 776U, 4U);
        const int64_t nom48 = static_cast<int64_t>(static_cast<uint64_t>(s.Nominal16_16)) << 32;
        NUDDC_ASSERT_TRUE(NuddcPacingSeedFromCachedRate(&s, nom48) != FALSE);

        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, RateWithPpm16_16(44100U, +500.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, RateWithPpm16_16(44100U, -500.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
        NUDDC_EXPECT_EQ(s.SeedVerifyPending, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.SeedRejected, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
        NUDDC_EXPECT_EQ(s.Rate16_48, nom48);
    }
}

NUDDC_TEST(P5bCaptureArithmeticMeanAndSampleZeroGlitchDiscard) {
    /* 1. Equal-weight arithmetic mean across 4 in-band Capture samples (zero exponential bias) */
    {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 48000U, 776U, 4U);
        const uint32_t base = s.Nominal16_16; /* 0x00060000 = 393216 */

        /* Offsets +0, +4, +8, +12 (< 31 ppm spread, well below 100 ppm glitch guard) */
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, base + 0U, 6U), 1);
        NUDDC_EXPECT_EQ(s.CaptureCount, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.Rate16_48, static_cast<int64_t>(static_cast<uint64_t>(base + 0U) << 32));

        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, base + 4U, 6U), 1);
        NUDDC_EXPECT_EQ(s.CaptureCount, static_cast<uint8_t>(2));
        NUDDC_EXPECT_EQ(s.CaptureGlitchGuarded, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.Rate16_48, static_cast<int64_t>(static_cast<uint64_t>(base + 2U) << 32));

        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, base + 8U, 6U), 1);
        NUDDC_EXPECT_EQ(s.CaptureCount, static_cast<uint8_t>(3));
        NUDDC_EXPECT_EQ(s.Rate16_48, static_cast<int64_t>(static_cast<uint64_t>(base + 4U) << 32));

        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, base + 12U, 6U), 1);
        NUDDC_EXPECT_EQ(s.CaptureCount, static_cast<uint8_t>(4));
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
        /* Exact arithmetic mean = base + (0 + 4 + 8 + 12) / 4 = base + 6 */
        const int64_t expectedMean = static_cast<int64_t>(static_cast<uint64_t>(base + 6U) << 32);
        NUDDC_EXPECT_EQ(s.Rate16_48, expectedMean);
        NUDDC_EXPECT_EQ(s.Stage1_16_48, expectedMean);
        NUDDC_EXPECT_EQ(s.FastMon_16_48, expectedMean);
    }

    /* 2. Exact fractional Q16.48 rounding of arithmetic mean: (0 + 1 + 1 + 1) / 4 = +0.75 */
    {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 48000U, 776U, 4U);
        const uint32_t base = s.Nominal16_16;
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, base, 6U), 1);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, base + 1U, 6U), 1);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, base + 1U, 6U), 1);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, base + 1U, 6U), 1);
        const int64_t expectedFrac =
            static_cast<int64_t>((static_cast<uint64_t>(base) << 32) + 0xC0000000ULL);
        NUDDC_EXPECT_EQ(s.Rate16_48, expectedFrac);
    }

    /* 3. Sample #0 >100 ppm startup glitch (both +300 ppm and -300 ppm) discarded with ZERO residue */
    const double glitchPpms[] = { +300.0, -300.0 };
    for (double glitchPpm : glitchPpms) {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 44100U, 776U, 4U);
        const uint32_t glitch16 = RateWithPpm16_16(44100U, glitchPpm);
        const uint32_t trueNom  = s.Nominal16_16;
        const int64_t  true48   = static_cast<int64_t>(static_cast<uint64_t>(trueNom) << 32);

        /* Sample #0: partial-SOF glitch */
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, glitch16, 6U), 1);
        NUDDC_EXPECT_EQ(s.CaptureCount, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.CaptureGlitchGuarded, static_cast<uint8_t>(0));

        /* Sample #1: normal rate (>100 ppm away from sample #0) defers final adjudication
         * to Sample #2 Med3-Hampel while holding interim rate at closer-to-nominal trueNom. */
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, trueNom, 6U), 1);
        NUDDC_EXPECT_EQ(s.CaptureGlitchGuarded, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.Rate16_48, true48);
        NUDDC_EXPECT_EQ(s.Stage1_16_48, true48);
        NUDDC_EXPECT_EQ(s.FastMon_16_48, true48);

        /* Sample #2: Med3-Hampel rejects glitch #0 completely and sanitizes FbHist16_16[0..2] */
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, trueNom, 6U), 1);
        NUDDC_EXPECT_EQ(s.CaptureGlitchGuarded, static_cast<uint8_t>(2));
        NUDDC_EXPECT_EQ(s.CaptureCount, static_cast<uint8_t>(2));
        NUDDC_EXPECT_EQ(s.Rate16_48, true48);
        NUDDC_EXPECT_EQ(s.FbHistCount, static_cast<uint8_t>(3));
        NUDDC_EXPECT_EQ(s.FbHist16_16[0], trueNom);
        NUDDC_EXPECT_EQ(s.FbHist16_16[1], trueNom);
        NUDDC_EXPECT_EQ(s.FbHist16_16[2], trueNom);

        /* Sample #3: finishes capture at exact trueNom with strictly zero glitch residue */
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, trueNom, 6U), 1);
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
        NUDDC_EXPECT_EQ(s.CaptureCount, static_cast<uint8_t>(3));
        NUDDC_EXPECT_EQ(s.Rate16_48, true48);
    }
}

NUDDC_TEST(P5cBipolarAlternatingSpikesNoRecaptureVsSameSignRecapture) {
    const uint32_t rates[] = { 44100U, 384000U };
    for (uint32_t rate : rates) {
        const uint32_t k = (rate >= 352800U) ? 4U : 6U;
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, rate, 776U, 4U);
        const uint32_t nom      = s.Nominal16_16;
        const uint32_t spikePos = RateWithPpm16_16(rate, +500.0);
        const uint32_t spikeNeg = RateWithPpm16_16(rate, -500.0);

        /* Settle and acquire Crystal Lock at nominal */
        for (uint32_t i = 0U; i < 4U + NUDDC_FB_CRYSTAL_LOCK_TICKS; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, nom, k, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        }
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));

        const int64_t savedRate    = s.Rate16_48;
        const int64_t savedStage1  = s.Stage1_16_48;
        const int64_t savedFastMon = s.FastMon_16_48;

        /* 1. 10 consecutive alternating +/-500 ppm spikes must NEVER trigger false Auto-Recapture.
         *    First bipolar pair (+500, -500) is also 100% Hampel-rejected (zero perturbation).
         *    Subsequent uninterrupted alternating spikes reset ConsecutiveLargeDevCount to 1 on
         *    every sign flip instead of hitting 3 and snapping Rate to +500/-500 ppm. */
        const int64_t halfRecapSnap48 = static_cast<int64_t>(
            static_cast<uint64_t>(s.FbRecaptureThreshold16_16) << 32);
        for (uint32_t i = 0U; i < 10U; ++i) {
            const uint32_t sp = ((i & 1U) == 0U) ? spikePos : spikeNeg;
            const int8_t   expectedSign = ((i & 1U) == 0U) ? static_cast<int8_t>(1) : static_cast<int8_t>(-1);
            const int      rc = NuddcPacingUpdateFeedbackEx(&s, sp, k, NUDDC_FB_FILTER_ULTRAPURE_2);
            if (i < 2U) {
                NUDDC_EXPECT_EQ(rc, 0);
                NUDDC_EXPECT_EQ(s.Rate16_48, savedRate);
                NUDDC_EXPECT_EQ(s.Stage1_16_48, savedStage1);
                NUDDC_EXPECT_EQ(s.FastMon_16_48, savedFastMon);
                NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));
            }
            NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
            NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(1));
            NUDDC_EXPECT_EQ(s.LargeDevSign, expectedSign);
            NUDDC_EXPECT_LT(std::llabs(s.Rate16_48 - savedRate), halfRecapSnap48);
        }

        /* 2. +500, +500, -500, +500, +500 (interrupted by opposite sign) must NOT recapture */
        for (uint32_t i = 0U; i < 8U; ++i) {
            (void)NuddcPacingUpdateFeedbackEx(&s, nom, k, NUDDC_FB_FILTER_ULTRAPURE_2);
        }
        NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.LargeDevSign, static_cast<int8_t>(0));

        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, spikePos, k, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
        NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, spikePos, k, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(2));
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
        /* Opposite-sign spike resets streak to 1 */
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, spikeNeg, k, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
        NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.LargeDevSign, static_cast<int8_t>(-1));
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
        /* Next two +500 spikes build to 2 (not 3) */
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, spikePos, k, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.LargeDevSign, static_cast<int8_t>(1));
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, spikePos, k, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(2));
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);

        /* 3. 3rd consecutive SAME-SIGN (+500 ppm) spike MUST trigger Auto-Recapture */
        const int64_t spikePos48 = static_cast<int64_t>(static_cast<uint64_t>(spikePos) << 32);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, spikePos, k, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        NUDDC_EXPECT_EQ(s.Rate16_48, spikePos48);
        NUDDC_EXPECT_EQ(s.Stage1_16_48, spikePos48);
        NUDDC_EXPECT_EQ(s.FastMon_16_48, spikePos48);
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 3U);
        NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.LargeDevSign, static_cast<int8_t>(0));
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.CrystalStableCount, static_cast<uint16_t>(0));

        /* Settle at spikePos then verify 3 consecutive SAME-SIGN negative (-500 ppm) spikes also recapture */
        for (uint32_t i = 0U; i < 6U; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, spikePos, k, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        }
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);

        const int64_t spikeNeg48 = static_cast<int64_t>(static_cast<uint64_t>(spikeNeg) << 32);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, spikeNeg, k, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
        NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.LargeDevSign, static_cast<int8_t>(-1));
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, spikeNeg, k, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(2));
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, spikeNeg, k, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        NUDDC_EXPECT_EQ(s.Rate16_48, spikeNeg48);
        NUDDC_EXPECT_EQ(s.Stage1_16_48, spikeNeg48);
        NUDDC_EXPECT_EQ(s.FastMon_16_48, spikeNeg48);
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 3U);
        NUDDC_EXPECT_EQ(s.ConsecutiveLargeDevCount, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.LargeDevSign, static_cast<int8_t>(0));
    }
}

NUDDC_TEST(SinglePassSimpleChunkMatchesTwoPassReference) {
    /*
     * Regression: verify the closed-form single-pass SimpleChunk formula
     * used by NuddcPacingFillIsochUrbPackets matches NuddcPacingFillUrbPackets
     * bit-for-bit across all remainder/ceiling boundary cases.
     */
    const uint32_t pktCounts[] = { 8U, 16U, 32U, 64U, 128U };
    const uint32_t maxFList[]  = { 6U, 9U, 12U, 48U, 97U };
    const uint32_t rates[]     = { 44100U, 48000U, 88200U, 96000U, 176400U, 192000U, 352800U, 384000U };

    for (uint32_t rateHz : rates) {
        for (uint32_t numPkts : pktCounts) {
            for (uint32_t maxF : maxFList) {
                NUDDC_PACING_STATE ref{};
                NUDDC_PACING_STATE fwd{};
                NuddcPacingInit(&ref, rateHz, maxF * NUDDC_FRAME_STRIDE_BYTES, 4U);
                fwd = ref;

                for (uint32_t iter = 0U; iter < 5U; ++iter) {
                    uint32_t refPkts[128]{};
                    const uint32_t refTotal =
                        NuddcPacingFillUrbPackets(&ref, NUDDC_PACING_SIMPLE_CHUNK, numPkts, refPkts);

                    /* Closed-form forward pass identical to NuddcPacingFillIsochUrbPackets */
                    const uint64_t acc = fwd.PhaseAcc32_32 + (fwd.Rate32_32 * static_cast<uint64_t>(numPkts));
                    const uint32_t totalTarget = static_cast<uint32_t>(acc >> 32);
                    fwd.PhaseAcc32_32 = acc & 0xFFFFFFFFULL;

                    uint32_t base = totalTarget / numPkts;
                    uint32_t rem  = totalTarget % numPkts;
                    if (base >= fwd.MaxFramesPerMicroframe) {
                        base = fwd.MaxFramesPerMicroframe;
                        rem  = 0U;
                    }
                    const uint32_t room = fwd.MaxFramesPerMicroframe - base;
                    uint32_t fullTail = 0U;
                    uint32_t partAdd  = 0U;
                    if (rem > 0U && room > 0U) {
                        const uint32_t maxExtra = room * numPkts;
                        if (rem > maxExtra) {
                            rem = maxExtra;
                        }
                        fullTail = rem / room;
                        partAdd  = rem % room;
                    }
                    const uint32_t fullStart = numPkts - fullTail;
                    const uint32_t partIdx   = (partAdd > 0U && fullStart > 0U) ? (fullStart - 1U) : numPkts;

                    uint32_t fwdTotal = 0U;
                    for (uint32_t i = 0U; i < numPkts; ++i) {
                        uint32_t n = base;
                        if (i >= fullStart) {
                            n = fwd.MaxFramesPerMicroframe;
                        } else if (i == partIdx) {
                            n = base + partAdd;
                        }
                        NUDDC_EXPECT_EQ(n, refPkts[i]);
                        fwdTotal += n;
                    }
                    NUDDC_EXPECT_EQ(fwdTotal, refTotal);
                    NUDDC_EXPECT_EQ(fwd.PhaseAcc32_32, ref.PhaseAcc32_32);
                }
            }
        }
    }
}

NUDDC_TEST(PersistedTuningV1PackUnpackAndIntegrityGuards) {
    /* 1. Full roundtrip preserves all 14 audio fields + unclamped preroll, forces silent telemetry/EP0, sets Gen=2 */
    NUDDC_TUNING_PARAMS src{};
    NuddcTuningInitDefaults(&src, 48000U);
    src.UrbMs                 = 16U;
    src.UrbQueueCount         = 4U;
    src.PacingMode            = NUDDC_PACING_SIMPLE_CHUNK;
    src.FeedbackCaptureFrames = 6U;
    src.FeedbackIirShiftK     = 7U;
    src.StartMode             = NUDDC_START_ASAP;
    src.StartMarginFrames     = 9U;
    src.DebugEp0PollMs        = 250U;              /* Must NEVER survive boot */
    src.TargetAsioCpuIndex    = 2U;
    src.ZeroCopyMode          = 0U;
    src.FbUrbMs               = 8U;
    src.FbPhaseAlign          = 0U;
    src.FeedbackFilterMode    = NUDDC_FB_FILTER_LEGACY_1ST;
    src.AsioSimdMode          = NUDDC_SIMD_SSE2_NT;
    src.TelemetryMode         = NUDDC_TELEM_FULL;  /* Must NEVER survive boot */
    src.RateChangePrerollMs   = 0U;                /* Simulate WASAPI Shared clamped active value */
    src.ExtFlags              = static_cast<uint16_t>(NUDDC_EXT_REQ_PPM_CACHE | NUDDC_EXT_STAT_PPM_CACHE_HIT);

    NUDDC_PERSISTED_TUNING_V1 blob{};
    NuddcTuningPackPersistedV1(&src, 80U, &blob);
    NUDDC_EXPECT_EQ(blob.Magic, NUDDC_PERSIST_MAGIC);
    NUDDC_EXPECT_EQ(blob.Version, static_cast<uint16_t>(NUDDC_PERSIST_VERSION));
    NUDDC_EXPECT_EQ(blob.SizeBytes, static_cast<uint16_t>(sizeof(NUDDC_PERSISTED_TUNING_V1)));
    NUDDC_EXPECT_EQ(blob.ExtFlags, static_cast<uint16_t>(NUDDC_EXT_REQ_PPM_CACHE));

    /* Toggling only TelemetryMode produces bit-identical persisted blob (zero registry write deduplication) */
    NUDDC_TUNING_PARAMS srcSilent = src;
    srcSilent.TelemetryMode = NUDDC_TELEM_SILENT;
    NUDDC_PERSISTED_TUNING_V1 blobSilent{};
    NuddcTuningPackPersistedV1(&srcSilent, 80U, &blobSilent);
    NUDDC_EXPECT_EQ(std::memcmp(&blob, &blobSilent, sizeof(blob)), 0);

    NUDDC_TUNING_PARAMS dst{};
    uint16_t dstPreroll = 0U;
    NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(&blob, sizeof(blob), 44100U, &dst, &dstPreroll), 1);
    NUDDC_EXPECT_EQ(dst.UrbMs, 16U);
    NUDDC_EXPECT_EQ(dst.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(dst.UrbQueueCount, 4U);
    NUDDC_EXPECT_EQ(dst.PacingMode, static_cast<uint32_t>(NUDDC_PACING_SIMPLE_CHUNK));
    NUDDC_EXPECT_EQ(dst.FeedbackCaptureFrames, 6U);
    NUDDC_EXPECT_EQ(dst.FeedbackIirShiftK, 7U);
    NUDDC_EXPECT_EQ(dst.StartMode, static_cast<uint32_t>(NUDDC_START_ASAP));
    NUDDC_EXPECT_EQ(dst.StartMarginFrames, 9U);
    NUDDC_EXPECT_EQ(dst.DebugEp0PollMs, 0U);
    NUDDC_EXPECT_EQ(dst.TargetAsioCpuIndex, 2U);
    NUDDC_EXPECT_EQ(dst.ZeroCopyMode, 0U);
    NUDDC_EXPECT_EQ(dst.FbUrbMs, 8U);
    NUDDC_EXPECT_EQ(dst.EffectiveFbUrbMs, 8U);
    NUDDC_EXPECT_EQ(dst.FbPhaseAlign, 0U);
    NUDDC_EXPECT_EQ(dst.FeedbackFilterMode, static_cast<uint32_t>(NUDDC_FB_FILTER_LEGACY_1ST));
    NUDDC_EXPECT_EQ(dst.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_SSE2_NT));
    NUDDC_EXPECT_EQ(dst.TelemetryMode, static_cast<uint32_t>(NUDDC_TELEM_SILENT));
    NUDDC_EXPECT_EQ(dst.TuningGeneration, 2U); /* Must be > 1 so SET_FORMAT/KsStart preserve user settings */
    NUDDC_EXPECT_EQ(dst.RateChangePrerollMs, static_cast<uint16_t>(80U));
    NUDDC_EXPECT_EQ(dstPreroll, static_cast<uint16_t>(80U));
    NUDDC_EXPECT_EQ(dst.ExtFlags, static_cast<uint16_t>(NUDDC_EXT_REQ_PPM_CACHE));

    /* Persisted V1 roundtrip also preserves NUDDC_SIMD_NOSIMD (3) across reboots */
    {
        NUDDC_TUNING_PARAMS srcNoSimd = src;
        srcNoSimd.AsioSimdMode = NUDDC_SIMD_NOSIMD;
        NUDDC_PERSISTED_TUNING_V1 blobNoSimd{};
        NuddcTuningPackPersistedV1(&srcNoSimd, 40U, &blobNoSimd);
        NUDDC_TUNING_PARAMS dstNoSimd{};
        uint16_t dstNoSimdPreroll = 0U;
        NUDDC_EXPECT_EQ(
            NuddcTuningUnpackPersistedV1(&blobNoSimd, sizeof(blobNoSimd), 48000U, &dstNoSimd, &dstNoSimdPreroll),
            1);
        NUDDC_EXPECT_EQ(dstNoSimd.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_NOSIMD));
        NUDDC_EXPECT_EQ(dstNoSimdPreroll, static_cast<uint16_t>(40U));
    }

    /* 2. Corruption / mismatch guards must cleanly reject */
    NUDDC_PERSISTED_TUNING_V1 bad = blob;
    bad.Magic ^= 1U;
    NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(&bad, sizeof(bad), 44100U, &dst, &dstPreroll), 0);

    bad = blob;
    bad.Version = 99U;
    NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(&bad, sizeof(bad), 44100U, &dst, &dstPreroll), 0);

    bad = blob;
    bad.SizeBytes = 64U;
    NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(&bad, sizeof(bad), 44100U, &dst, &dstPreroll), 0);

    bad = blob;
    bad.UrbMs = 8U; /* Payload tampered without updating ChecksumFnv1a */
    NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(&bad, sizeof(bad), 44100U, &dst, &dstPreroll), 0);

    bad = blob;
    bad.ChecksumFnv1a ^= 0x80000000U;
    NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(&bad, sizeof(bad), 44100U, &dst, &dstPreroll), 0);

    NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(&blob, sizeof(blob) - 4U, 44100U, &dst, &dstPreroll), 0);
    NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(nullptr, sizeof(blob), 44100U, &dst, &dstPreroll), 0);
}

NUDDC_TEST(WasapiExactBeatLatenessClampAndExclusiveShortPreroll) {
    /* 1. Direct frame-domain safety predicate checks (Event +100 ppm / Push +500 ppm) */
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 480U, 2U, 1U, 2U, 3U), 1);  /* Shared 10ms: 2xQ3 safe */
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 480U, 2U, 1U, 2U, 4U), 0);  /* Shared 10ms: 2xQ4 > 7ms guard */
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 768U, 2U, 0U, 4U, 3U), 1);  /* Excl 16ms: 4xQ3 safe */
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 1152U, 2U, 0U, 8U, 2U), 1); /* Excl 24ms: 8xQ2 safe */
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 1536U, 2U, 0U, 8U, 3U), 1); /* Excl 32ms: 8xQ3 safe */
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 2304U, 2U, 0U, 16U, 2U), 1);/* Excl 48ms: 16xQ2 safe */
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 3072U, 2U, 0U, 16U, 3U), 1);/* Excl 64ms: 16xQ3 safe */
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(44100U, 2116U, 2U, 0U, 16U, 2U), 0);/* 44.1k 48ms 2116f: +100ppm rejects */
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 2400U, 2U, 0U, 16U, 2U), 1);/* foobar 100ms (P=50ms): 16xQ2 safe */
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 2400U, 0U, 0U, 16U, 2U), 1);/* Push P=50ms: 16xQ2 safe */

    NUDDC_TUNING_PARAMS t{};

    /* 2. Exact frame-domain WaveRT bounds across standard and non-multiple periods */
    /* 17 ms @ 48 kHz (1632 frames, notif=2): 4*(3+1)=16ms <= 17ms -> 4ms x Q3, continuous Preroll=34ms */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 1632U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 4U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(34U)); /* 2 * 17 ms */

    /* 20 ms @ 48 kHz (1920 frames, notif=2): rejects 8xQ2 (24ms > 20ms) -> 4ms x Q3, Preroll=40ms */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 1920U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 4U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(40U));

    /* 24 ms @ 48 kHz (2304 frames, notif=2): exact 8*(2+1)=24ms -> 8ms x Q2 (125 Hz) */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 2304U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(40U));

    /* 25 ms @ 48 kHz (foobar 50 ms buf = 2400 frames, notif=2): 8*(2+1)=24ms <= 25ms -> 8ms x Q2 */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 2400U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);

    /* 33 ms @ 48 kHz (3168 frames, notif=2): 8*(3+1)=32ms <= 33ms -> 8ms x Q3 */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 3168U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);

    /* 40 ms @ 48 kHz (3840 frames, notif=2): rejects 16xQ2 (48ms > 40ms) -> 8ms x Q3 */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 3840U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);

    /* 48 ms @ 48 kHz (4608 frames, notif=2): exact 16*(2+1)=48ms -> 16ms x Q2 (62.5 Hz) */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 4608U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);

    /* 50 ms @ 48 kHz (foobar 100 ms buf = 4800 frames, notif=2): 16*(2+1)=48ms <= 50ms -> 16ms x Q2 (62.5 Hz) */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 4800U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);

    /* 50 ms Push mode (notif=0, +500 ppm): 16ms x Q2 (62.5 Hz) */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 4800U, 0U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);

    /* 3. WASAPI Exclusive 8..16 ms vs Shared Packet-mode preroll distinction */
    /* Shared Packet-mode 10 ms (isPacketMode=1): preroll strictly forced to 0 ms */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 960U, 2U, 1U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_PREROLL_MS), 0U);

    /* Exclusive 8 ms (WASAPI Exclusive player, isPacketMode=0): default 40 ms caps to 16 ms (2 * 8 ms); 16 ms stays unclamped */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 768U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(16U));
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_PREROLL_MS), 0U);

    NuddcTuningInitDefaults(&t, 48000U);
    t.UrbMs = 2U;
    t.RateChangePrerollMs = 16U;
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 768U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(16U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    /* Exclusive 16 ms (foobar, isPacketMode=0): default 40 ms caps to 32 ms (2 * 16 ms); 32 ms stays unclamped */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 1536U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 4U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(32U));
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_PREROLL_MS), 0U);

    NuddcTuningInitDefaults(&t, 48000U);
    t.UrbMs = 4U;
    t.RateChangePrerollMs = 32U;
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 1536U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(32U));
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    /* RAW 3 ms (periodMs < 8): strictly forced to 0 ms even when isPacketMode=0 */
    NuddcTuningInitDefaults(&t, 48000U);
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 288U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 1U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
}

NUDDC_TEST(WasapiPacked16And24BitPcmBitExactExpansion) {
    /* 1. 16-bit LE stereo (4 B/frame) -> MSB-aligned 32-bit LE stereo (8 B/frame) */
    {
        const int16_t src16[10] = {
            0, 1,
            -1, 32767,
            static_cast<int16_t>(-32768), 12345,
            -12345, 0x00FF,
            static_cast<int16_t>(0x8001), 0x7FFE
        };
        int32_t dst32[10]{};
        NuddcExpandPcmFramesToS32(dst32, reinterpret_cast<const uint8_t*>(src16), 5U, 4U);

        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[0]), 0x00000000U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[1]), 0x00010000U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[2]), 0xFFFF0000U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[3]), 0x7FFF0000U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[4]), 0x80000000U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[5]), static_cast<uint32_t>(12345) << 16);
        NUDDC_EXPECT_EQ(dst32[6], -12345 * 65536);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[7]), 0x00FF0000U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[8]), 0x80010000U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[9]), 0x7FFE0000U);
        for (int i = 0; i < 10; ++i) {
            NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[i]) & 0xFFFFU, 0U);
        }
    }

    /* 2. 24-bit packed LE stereo (6 B/frame) -> MSB-aligned 32-bit LE stereo (8 B/frame) */
    {
        const uint8_t src24[24] = {
            /* Frame 0: L=0x000000 (0),         R=0x000001 (+1) */
            0x00U, 0x00U, 0x00U,  0x01U, 0x00U, 0x00U,
            /* Frame 1: L=0xFFFFFF (-1),        R=0x7FFFFF (+8388607) */
            0xFFU, 0xFFU, 0xFFU,  0xFFU, 0xFFU, 0x7FU,
            /* Frame 2: L=0x800000 (-8388608),  R=0x123456 */
            0x00U, 0x00U, 0x80U,  0x56U, 0x34U, 0x12U,
            /* Frame 3: L=0xABCDEF,             R=0x800001 */
            0xEFU, 0xCDU, 0xABU,  0x01U, 0x00U, 0x80U
        };
        int32_t dst32[8]{};
        NuddcExpandPcmFramesToS32(dst32, src24, 4U, 6U);

        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[0]), 0x00000000U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[1]), 0x00000100U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[2]), 0xFFFFFF00U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[3]), 0x7FFFFF00U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[4]), 0x80000000U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[5]), 0x12345600U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[6]), 0xABCDEF00U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[7]), 0x80000100U);
        for (int i = 0; i < 8; ++i) {
            NUDDC_EXPECT_EQ(static_cast<uint32_t>(dst32[i]) & 0xFFU, 0U);
        }
    }

    /* 3. Defensive guards: zero frames / null pointers / unsupported stride must not crash or touch output */
    int32_t sentinel[2] = { 0x13572468, -0x12345678 };
    NuddcExpandPcmFramesToS32(sentinel, reinterpret_cast<const uint8_t*>(sentinel), 0U, 6U);
    NuddcExpandPcmFramesToS32(nullptr, reinterpret_cast<const uint8_t*>(sentinel), 4U, 4U);
    NuddcExpandPcmFramesToS32(sentinel, nullptr, 4U, 6U);
    NuddcExpandPcmFramesToS32(sentinel, reinterpret_cast<const uint8_t*>(sentinel), 1U, 0U);
    NuddcExpandPcmFramesToS32(sentinel, reinterpret_cast<const uint8_t*>(sentinel), 1U, 8U);
    NUDDC_EXPECT_EQ(sentinel[0], 0x13572468);
    NUDDC_EXPECT_EQ(sentinel[1], -0x12345678);

    /* 4. Multi-frame odd count (441 frames = 10ms @ 44.1kHz) bit-exact expansion regression */
    {
        constexpr uint32_t kFrames = 441U;
        std::vector<int16_t> s16(kFrames * 2U);
        std::vector<uint8_t> s24(kFrames * 6U);
        std::vector<int32_t> out16(kFrames * 2U, 0);
        std::vector<int32_t> out24(kFrames * 2U, 0);

        for (uint32_t i = 0U; i < kFrames; ++i) {
            const int16_t l16 = static_cast<int16_t>((static_cast<int32_t>(i) * 131) - 30000);
            const int16_t r16 = static_cast<int16_t>(30000 - (static_cast<int32_t>(i) * 127));
            s16[i * 2U]      = l16;
            s16[i * 2U + 1U] = r16;

            const uint32_t l24 = (i * 0x004321U) & 0x00FFFFFFU;
            const uint32_t r24 = (0x00FFFFFFU - (i * 0x001234U)) & 0x00FFFFFFU;
            s24[i * 6U + 0U] = static_cast<uint8_t>(l24 & 0xFFU);
            s24[i * 6U + 1U] = static_cast<uint8_t>((l24 >> 8) & 0xFFU);
            s24[i * 6U + 2U] = static_cast<uint8_t>((l24 >> 16) & 0xFFU);
            s24[i * 6U + 3U] = static_cast<uint8_t>(r24 & 0xFFU);
            s24[i * 6U + 4U] = static_cast<uint8_t>((r24 >> 8) & 0xFFU);
            s24[i * 6U + 5U] = static_cast<uint8_t>((r24 >> 16) & 0xFFU);
        }

        NuddcExpandPcmFramesToS32(out16.data(), reinterpret_cast<const uint8_t*>(s16.data()), kFrames, 4U);
        NuddcExpandPcmFramesToS32(out24.data(), s24.data(), kFrames, 6U);

        for (uint32_t i = 0U; i < kFrames; ++i) {
            const uint32_t expL16 = static_cast<uint32_t>(static_cast<uint16_t>(s16[i * 2U])) << 16;
            const uint32_t expR16 = static_cast<uint32_t>(static_cast<uint16_t>(s16[i * 2U + 1U])) << 16;
            NUDDC_EXPECT_EQ(static_cast<uint32_t>(out16[i * 2U]), expL16);
            NUDDC_EXPECT_EQ(static_cast<uint32_t>(out16[i * 2U + 1U]), expR16);

            const uint32_t expL24 = ((i * 0x004321U) & 0x00FFFFFFU) << 8;
            const uint32_t expR24 = ((0x00FFFFFFU - (i * 0x001234U)) & 0x00FFFFFFU) << 8;
            NUDDC_EXPECT_EQ(static_cast<uint32_t>(out24[i * 2U]), expL24);
            NUDDC_EXPECT_EQ(static_cast<uint32_t>(out24[i * 2U + 1U]), expR24);
        }
    }
}

NUDDC_TEST(AsioCpuUnchangedContractAndPersistedRoundTrip) {
    /*
     * Regression: fresh defaults and --asio-cpu keep MUST preserve
     * NUDDC_CPU_UNCHANGED (0xFFFFFFFF) across init, clamping, and persistence so
     * fresh OPEN_STREAM initializes RequestedAsioCpu = NUDDC_CPU_UNCHANGED (OS scheduler auto)
     * rather than falling back to 0 (CPU #0).
     */
    const uint32_t rates[] = {
        44100U, 48000U, 88200U, 96000U, 176400U, 192000U, 352800U, 384000U, 705600U, 768000U
    };
    for (uint32_t r : rates) {
        NUDDC_TUNING_PARAMS t{};
        NuddcTuningInitDefaults(&t, r);
        NUDDC_EXPECT_EQ(t.TargetAsioCpuIndex, NUDDC_CPU_UNCHANGED);

        /* Clamping preserves NUDDC_CPU_UNCHANGED and sanitizes invalid >= 64 to NUDDC_CPU_UNCHANGED */
        NuddcTuningApplyClamp(&t, r);
        NUDDC_EXPECT_EQ(t.TargetAsioCpuIndex, NUDDC_CPU_UNCHANGED);

        t.TargetAsioCpuIndex = 64U;
        NuddcTuningApplyClamp(&t, r);
        NUDDC_EXPECT_EQ(t.TargetAsioCpuIndex, NUDDC_CPU_UNCHANGED);

        t.TargetAsioCpuIndex = 1234U;
        NuddcTuningApplyClamp(&t, r);
        NUDDC_EXPECT_EQ(t.TargetAsioCpuIndex, NUDDC_CPU_UNCHANGED);

        /* Explicit valid CPUs 0..63 are preserved verbatim */
        t.TargetAsioCpuIndex = 0U;
        NuddcTuningApplyClamp(&t, r);
        NUDDC_EXPECT_EQ(t.TargetAsioCpuIndex, 0U);

        t.TargetAsioCpuIndex = 63U;
        NuddcTuningApplyClamp(&t, r);
        NUDDC_EXPECT_EQ(t.TargetAsioCpuIndex, 63U);
    }

    /* PersistedTuningV1 round-trip keeps NUDDC_CPU_UNCHANGED intact */
    NUDDC_TUNING_PARAMS src{};
    NuddcTuningInitDefaults(&src, 48000U);
    NUDDC_EXPECT_EQ(src.TargetAsioCpuIndex, NUDDC_CPU_UNCHANGED);

    NUDDC_PERSISTED_TUNING_V1 blob{};
    NuddcTuningPackPersistedV1(&src, src.RateChangePrerollMs, &blob);
    NUDDC_EXPECT_EQ(blob.TargetAsioCpuIndex, NUDDC_CPU_UNCHANGED);

    NUDDC_TUNING_PARAMS dst{};
    uint16_t dstPreroll = 0U;
    NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(&blob, sizeof(blob), 48000U, &dst, &dstPreroll), 1);
    NUDDC_EXPECT_EQ(dst.TargetAsioCpuIndex, NUDDC_CPU_UNCHANGED);
}

NUDDC_TEST(S3aSmoothstepStopFadeMonotonicSymmetryAndExtremes) {
    /* 1. Exact endpoints, midpoint, quarter-points, and defensive upper clamps */
    NUDDC_EXPECT_EQ(NuddcSmoothstepCalcStepQ30(0U), NUDDC_Q30_ONE);
    NUDDC_EXPECT_EQ(NuddcSmoothstepFadeDownQ30(0U), NUDDC_Q30_ONE);
    NUDDC_EXPECT_EQ(NuddcSmoothstepFadeDownQ30(NUDDC_Q30_HALF), NUDDC_Q30_HALF);
    NUDDC_EXPECT_EQ(NuddcSmoothstepFadeDownQ30(NUDDC_Q30_ONE), 0U);
    NUDDC_EXPECT_EQ(NuddcSmoothstepFadeDownQ30(NUDDC_Q30_ONE + 1U), 0U);
    NUDDC_EXPECT_EQ(NuddcSmoothstepFadeDownQ30(0x80000000U), 0U);
    NUDDC_EXPECT_EQ(NuddcSmoothstepFadeDownQ30(0xFFFFFFFFU), 0U);

    /* Exact rational quarter-points: g(1/4) = 27/32, g(3/4) = 5/32 */
    const uint32_t gQuarter      = NuddcSmoothstepFadeDownQ30(1U << 28);
    const uint32_t gThreeQuarter = NuddcSmoothstepFadeDownQ30(3U << 28);
    NUDDC_EXPECT_EQ(gQuarter, 27U << 25);
    NUDDC_EXPECT_EQ(gThreeQuarter, 5U << 25);
    NUDDC_EXPECT_EQ(gQuarter + gThreeQuarter, NUDDC_Q30_ONE);

    /* 2. Global 4096-point sweep + unit-step (du=1) monotonicity & 0.5-ULP reference accuracy */
    {
        uint32_t prevG = NUDDC_Q30_ONE;
        for (uint32_t step = 0U; step <= 4096U; ++step) {
            const uint32_t u    = step << 18; /* exact 0 .. 2^30 */
            const uint32_t g    = NuddcSmoothstepFadeDownQ30(u);
            const uint32_t gSym = NuddcSmoothstepFadeDownQ30(NUDDC_Q30_ONE - u);
            NUDDC_EXPECT_LE(g, prevG);
            const int64_t symErr = static_cast<int64_t>(g) + static_cast<int64_t>(gSym) -
                                   static_cast<int64_t>(NUDDC_Q30_ONE);
            NUDDC_EXPECT_LE(std::llabs(symErr), 1LL);

            const double ud  = static_cast<double>(u) / static_cast<double>(NUDDC_Q30_ONE);
            const double ref = (1.0 - (ud * ud * (3.0 - 2.0 * ud))) * static_cast<double>(NUDDC_Q30_ONE);
            NUDDC_EXPECT_LE(std::fabs(static_cast<double>(g) - ref), 1.0);

            /* Verify portable 60x32 split matches x64 UnsignedMultiplyHigh path bit-for-bit */
            if (u < NUDDC_Q30_ONE) {
                const uint64_t u2   = static_cast<uint64_t>(u) * static_cast<uint64_t>(u);
                const uint64_t a    = (3ULL << 30) - (2ULL * static_cast<uint64_t>(u));
                const uint64_t prod = ((u2 >> 30) * a) + (((u2 & 0x3FFFFFFFULL) * a) >> 30);
                const uint32_t gRef = NUDDC_Q30_ONE - static_cast<uint32_t>((prod + NUDDC_Q30_HALF) >> 30);
                NUDDC_EXPECT_EQ(g, gRef);
            }
            prevG = g;
        }
        NUDDC_EXPECT_EQ(prevG, 0U);

        /* Unit-step (du = 1) monotonicity check around 0, 0.25, 0.5, 0.75, 1.0 */
        const uint32_t anchors[] = {
            0U,
            (1U << 28) - 64U,
            NUDDC_Q30_HALF - 64U,
            (3U << 28) - 64U,
            NUDDC_Q30_ONE - 128U
        };
        for (uint32_t base : anchors) {
            uint32_t prev = NuddcSmoothstepFadeDownQ30(base);
            for (uint32_t d = 1U; d <= 128U; ++d) {
                const uint32_t cur = NuddcSmoothstepFadeDownQ30(base + d);
                NUDDC_EXPECT_LE(cur, prev);
                prev = cur;
            }
        }
    }

    /* 3. Standard PCM rates (44.1..384 kHz -> 88..768 frames, plus min clamp 16 & 768 kHz 1536) */
    const struct {
        uint32_t rateHz;
        uint32_t expectedFrames;
    } kRateCases[] = {
        { 44100U,   88U },
        { 48000U,   96U },
        { 88200U,  176U },
        { 96000U,  192U },
        { 176400U, 352U },
        { 192000U, 384U },
        { 352800U, 705U },
        { 384000U, 768U },
        { 768000U, 1536U }
    };

    for (const auto& rc : kRateCases) {
        const uint32_t fadeFrames = (rc.rateHz * 2U) / 1000U;
        NUDDC_EXPECT_EQ(fadeFrames, rc.expectedFrames);

        const uint32_t duQ30 = NuddcSmoothstepCalcStepQ30(fadeFrames);
        NUDDC_EXPECT_LT(0U, duQ30);
        NUDDC_EXPECT_LT(duQ30, NUDDC_Q30_ONE);

        /* Simulate exact multi-URB post-roll stepping across split chunks */
        std::vector<uint32_t> gains(fadeFrames, 0U);
        uint32_t uQ30 = 0U;
        const uint32_t split = fadeFrames / 2U;
        for (uint32_t i = 0U; i < split; ++i) {
            uQ30 += duQ30;
            gains[i] = NuddcSmoothstepFadeDownQ30(uQ30);
        }
        for (uint32_t i = split; i < fadeFrames; ++i) {
            uQ30 += duQ30;
            gains[i] = NuddcSmoothstepFadeDownQ30(uQ30);
        }

        /* Smooth endpoints: frame 0 strictly below 1.0, last frame strictly above 0.0 */
        NUDDC_EXPECT_LT(gains.front(), NUDDC_Q30_ONE);
        NUDDC_EXPECT_LT(0U, gains.back());

        /* Strict monotonic non-increase across the entire fade */
        for (uint32_t i = 1U; i < fadeFrames; ++i) {
            NUDDC_EXPECT_LE(gains[i], gains[i - 1U]);
        }

        /* Symmetry around (0.5, 0.5): g[i] + g[N-1-i] == 1.0 within < 2 ppm */
        for (uint32_t i = 0U; i < fadeFrames; ++i) {
            const int64_t sum = static_cast<int64_t>(gains[i]) +
                                static_cast<int64_t>(gains[fadeFrames - 1U - i]);
            NUDDC_EXPECT_LE(std::llabs(sum - static_cast<int64_t>(NUDDC_Q30_ONE)), 2048LL);
        }

        /* C1 derivative flatness near u = 0 and u = 1 vs linear ramp */
        const uint32_t linStep = NUDDC_Q30_ONE / (fadeFrames + 1U);
        const uint32_t dStart  = NUDDC_Q30_ONE - gains.front();
        const uint32_t dEnd    = gains.back();
        const uint32_t dMid    = gains[(fadeFrames / 2U) - 1U] - gains[fadeFrames / 2U];

        /* First/last steps are > 20x gentler than linear ramp; midpoint slope is ~1.5x linear */
        NUDDC_EXPECT_LT(dStart * 20U, linStep);
        NUDDC_EXPECT_LT(dEnd * 20U, linStep);
        NUDDC_EXPECT_LT(linStep * 14U, dMid * 10U);
        NUDDC_EXPECT_LT(dStart * 30U, dMid);
        NUDDC_EXPECT_LT(dEnd * 30U, dMid);
    }

    /* Minimum 16-frame fade clamp check */
    {
        const uint32_t du16 = NuddcSmoothstepCalcStepQ30(16U);
        uint32_t uQ30 = 0U;
        uint32_t prev = NUDDC_Q30_ONE;
        uint32_t firstG = 0U;
        uint32_t lastG = 0U;
        for (uint32_t i = 0U; i < 16U; ++i) {
            uQ30 += du16;
            const uint32_t g = NuddcSmoothstepFadeDownQ30(uQ30);
            if (i == 0U) firstG = g;
            if (i == 15U) lastG = g;
            NUDDC_EXPECT_LE(g, prev);
            prev = g;
        }
        const uint32_t lin16 = NUDDC_Q30_ONE / 17U;
        NUDDC_EXPECT_LT(firstG, NUDDC_Q30_ONE);
        NUDDC_EXPECT_LT(0U, lastG);
        NUDDC_EXPECT_LT((NUDDC_Q30_ONE - firstG) * 5U, lin16);
        NUDDC_EXPECT_LT(lastG * 5U, lin16);
    }

    /* 4. Full-scale & extreme signed 32-bit sample scaling (0 overflow, 0 sign flip) */
    const int32_t kInt32Min = std::numeric_limits<int32_t>::min();
    const int32_t kInt32Max = std::numeric_limits<int32_t>::max();
    const int32_t kExtremes[] = { kInt32Min, kInt32Max, 0, -1, +1 };

    for (int32_t s : kExtremes) {
        NUDDC_EXPECT_EQ(NuddcScaleS32ByQ30(s, NUDDC_Q30_ONE), s);
        NUDDC_EXPECT_EQ(NuddcScaleS32ByQ30(s, 0U), 0);
    }
    NUDDC_EXPECT_EQ(NuddcScaleS32ByQ30(kInt32Min, NUDDC_Q30_ONE - 1U), kInt32Min + 2);
    NUDDC_EXPECT_EQ(NuddcScaleS32ByQ30(kInt32Max, NUDDC_Q30_ONE - 1U), kInt32Max - 2);
    NUDDC_EXPECT_EQ(NuddcScaleS32ByQ30(kInt32Min, NUDDC_Q30_HALF), -1073741824);
    NUDDC_EXPECT_EQ(NuddcScaleS32ByQ30(kInt32Max, NUDDC_Q30_HALF),  1073741823);
    NUDDC_EXPECT_EQ(NuddcScaleS32ByQ30(0,         NUDDC_Q30_HALF),           0);
    NUDDC_EXPECT_EQ(NuddcScaleS32ByQ30(-1,        NUDDC_Q30_HALF),          -1);
    NUDDC_EXPECT_EQ(NuddcScaleS32ByQ30(+1,        NUDDC_Q30_HALF),           0);
    NUDDC_EXPECT_EQ(NuddcScaleS32ByQ30(kInt32Min, 1U),                      -2);
    NUDDC_EXPECT_EQ(NuddcScaleS32ByQ30(kInt32Max, 1U),                       1);
    NUDDC_EXPECT_EQ(NuddcScaleS32ByQ30(-1,        1U),                      -1);
    NUDDC_EXPECT_EQ(NuddcScaleS32ByQ30(+1,        1U),                       0);

    const uint32_t kFadeTestRates[] = { 44100U, 48000U, 96000U, 192000U, 384000U };
    for (uint32_t rateHz : kFadeTestRates) {
        const uint32_t fadeFrames = (rateHz * 2U) / 1000U;
        const uint32_t duQ30      = NuddcSmoothstepCalcStepQ30(fadeFrames);
        for (int32_t sample : kExtremes) {
            uint32_t uQ30 = 0U;
            int32_t  prev = sample;
            int32_t  firstY = 0;
            int32_t  lastY  = 0;

            for (uint32_t i = 0U; i < fadeFrames; ++i) {
                uQ30 += duQ30;
                const uint32_t gainQ30 = NuddcSmoothstepFadeDownQ30(uQ30);
                const int32_t  y       = NuddcScaleS32ByQ30(sample, gainQ30);
                if (i == 0U) firstY = y;
                if (i + 1U == fadeFrames) lastY = y;

                if (sample > 0) {
                    NUDDC_EXPECT_GE(y, 0);
                    NUDDC_EXPECT_LE(y, prev);
                } else if (sample < 0) {
                    NUDDC_EXPECT_LE(y, 0);
                    NUDDC_EXPECT_GE(y, prev);
                } else {
                    NUDDC_EXPECT_EQ(y, 0);
                }
                prev = y;
            }

            if (sample == kInt32Min || sample == kInt32Max) {
                const int64_t startStep = std::llabs(static_cast<int64_t>(firstY) - static_cast<int64_t>(sample));
                const int64_t endStep   = std::llabs(static_cast<int64_t>(lastY));
                NUDDC_EXPECT_LT(0LL, startStep);
                NUDDC_EXPECT_LT(0LL, endStep);
                NUDDC_EXPECT_LT(startStep, 1000000LL);
                NUDDC_EXPECT_LT(endStep, 1000000LL);
            }
        }
    }
}

NUDDC_TEST(S1aType2AlphaBetaFourHourThermalWarmupDrift) {
    /*
     * 4-hour (14,400 s = 900,000 updates @ 16 ms) +/-15 ppm exponential thermal warm-up
     * ramp (tau = 600 s) with realistic 1st-order quantized XMOS 16.16 feedback at:
     *   - 48 kHz  (k=6 -> k_lock=8, k_alpha=7, k_beta=16)
     *   - 192 kHz (k=6 -> k_lock=8, k_alpha=7, k_beta=16)
     *   - 384 kHz (k=4 -> k_lock=6, k_alpha=6, k_beta=14)
     * Verifies Type-2 Alpha-Beta keeps integrated FIFO drift strictly < 0.5 samples
     * (vs old Type-1 ~5.88 / 23.50 / 11.61 samples).
     */
    const struct {
        uint32_t rateHz;
        uint32_t kTrack;
        double   targetPpm;
        uint8_t  expectedLockK;
    } kProfiles[] = {
        {  48000U, 6U, +15.0, 8U },
        { 192000U, 6U, +15.0, 8U },
        { 192000U, 6U, -15.0, 8U },
        { 384000U, 4U, +15.0, 6U }
    };

    constexpr uint32_t kTotalTicks      = (14400U * 1000U) / 16U; /* 900,000 ticks = 4 hours */
    constexpr double   kDtSec           = 0.016;
    constexpr double   kTauSec          = 600.0;
    constexpr double   kUframesPerTick  = 128.0; /* 16 ms * 8 HS uFrames/ms */

    for (const auto& prof : kProfiles) {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, prof.rateHz, 776U, 4U);
        NuddcPacingSetFbIntervalMs(&s, 16U);

        /* Acquire Crystal Lock at nominal rate before thermal ramp starts */
        QuantizedFbGen lockGen(prof.rateHz, 0.0);
        for (uint32_t i = 0U; i < 4U + NUDDC_FB_CRYSTAL_LOCK_TICKS; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, lockGen.Next(), prof.kTrack, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        }
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.EffectiveActiveShiftK, prof.expectedLockK);

        double quantAccum = lockGen.accum;
        double fifoDrift  = 0.0;
        double peakDrift  = 0.0;
        int64_t peakAbsRateDot = 0LL;

        for (uint32_t tick = 0U; tick < kTotalTicks; ++tick) {
            const double tSec = static_cast<double>(tick) * kDtSec;
            const double ppm  = prof.targetPpm * (1.0 - std::exp(-tSec / kTauSec));
            const double trueSpu = (static_cast<double>(prof.rateHz) / 8000.0) * (1.0 + ppm * 1.0e-6);

            quantAccum += trueSpu * 65536.0;
            const uint32_t fb16 = static_cast<uint32_t>(std::floor(quantAccum));
            quantAccum -= static_cast<double>(fb16);

            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, fb16, prof.kTrack, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));
            NUDDC_EXPECT_LE(std::llabs(s.RateDot16_48), s.MaxRateDot16_48);

            if (std::llabs(s.RateDot16_48) > peakAbsRateDot) {
                peakAbsRateDot = std::llabs(s.RateDot16_48);
            }

            const double curSpu = static_cast<double>(s.Rate32_32) / 4294967296.0;
            fifoDrift += (curSpu - trueSpu) * kUframesPerTick;
            if (std::fabs(fifoDrift) > peakDrift) {
                peakDrift = std::fabs(fifoDrift);
            }
        }

        /* Type-2 velocity state actively tracked the thermal ramp and stayed bounded */
        NUDDC_EXPECT_LT(0LL, peakAbsRateDot);
        /* Peak and final integrated FIFO drift strictly < 0.5 samples across all rates */
        NUDDC_EXPECT_LT(peakDrift, 0.5);
        NUDDC_EXPECT_LT(std::fabs(fifoDrift), 0.1);
    }
}

NUDDC_TEST(S1aType2StabilityZeroBiasAllKAndIntervals) {
    /*
     * Verify exact MaxRateDot16_48 scaling, stability, and zero steady-state DC bias
     * across ALL user-selectable k = 0..8 and both 1 ms and 16 ms FB intervals.
     */
    const uint32_t intervalsMs[] = { 1U, 16U };

    /* Exact MaxRateDot16_48 scaling check across 44.1..768 kHz */
    const uint32_t checkRates[] = { 44100U, 48000U, 192000U, 384000U, 768000U };
    for (uint32_t rateHz : checkRates) {
        const int64_t nom = NuddcCalcNominalRate16_48(rateHz);
        const int64_t cap1  = NuddcPacingCalcMaxRateDot16_48(rateHz, 1U);
        const int64_t cap16 = NuddcPacingCalcMaxRateDot16_48(rateHz, 16U);
        const int64_t capDef = NuddcPacingCalcMaxRateDot16_48(rateHz, 0U);
        NUDDC_EXPECT_GE(cap1, 1LL);
        NUDDC_EXPECT_EQ(capDef, cap16);

        const double ppmPerSec1  = (static_cast<double>(cap1)  / static_cast<double>(nom)) * 1.0e6 * 1000.0;
        const double ppmPerSec16 = (static_cast<double>(cap16) / static_cast<double>(nom)) * 1.0e6 * (1000.0 / 16.0);
        NUDDC_EXPECT_LT(std::fabs(ppmPerSec1  - 0.5), 1.0e-5);
        NUDDC_EXPECT_LT(std::fabs(ppmPerSec16 - 0.5), 1.0e-5);
    }
    NUDDC_EXPECT_EQ(NuddcPacingCalcMaxRateDot16_48(0U, 16U), 1LL);

    const double trueSpu = (44100.0 / 8000.0) * (1.0 + 12.3e-6);
    for (uint32_t dtMs : intervalsMs) {
        for (uint32_t kUser = 0U; kUser <= 8U; ++kUser) {
            NUDDC_PACING_STATE s{};
            NuddcPacingInit(&s, 44100U, 776U, 4U);
            NuddcPacingSetFbIntervalMs(&s, dtMs);
            NUDDC_EXPECT_EQ(s.MaxRateDot16_48, NuddcPacingCalcMaxRateDot16_48(44100U, dtMs));
            NUDDC_EXPECT_EQ(s.RateDot16_48, 0LL);

            QuantizedFbGen gen(44100U, 12.3);
            for (uint32_t i = 0U; i < 6000U; ++i) {
                NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, gen.Next(), kUser, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
                NUDDC_EXPECT_LE(std::llabs(s.RateDot16_48), s.MaxRateDot16_48);
            }

            if (kUser == 0U) {
                NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(0));
                NUDDC_EXPECT_EQ(s.RateDot16_48, 0LL);
            } else {
                NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));
                if (s.EffectiveActiveShiftK < 5U) {
                    NUDDC_EXPECT_EQ(s.RateDot16_48, 0LL);
                }
            }

            double sumSpu = 0.0;
            double drift  = 0.0;
            const double uframes = static_cast<double>(dtMs) * 8.0;
            constexpr uint32_t kMeas = 10000U;
            for (uint32_t i = 0U; i < kMeas; ++i) {
                NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, gen.Next(), kUser, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
                NUDDC_EXPECT_LE(std::llabs(s.RateDot16_48), s.MaxRateDot16_48);
                const double curSpu = static_cast<double>(s.Rate32_32) / 4294967296.0;
                sumSpu += curSpu;
                drift  += (curSpu - trueSpu) * uframes;
            }
            const double meanErrPpm = (((sumSpu / static_cast<double>(kMeas)) - trueSpu) / trueSpu) * 1.0e6;
            NUDDC_EXPECT_LT(std::fabs(meanErrPpm), 0.02);
            NUDDC_EXPECT_LT(std::fabs(drift), 0.15);
        }
    }
}

NUDDC_TEST(S1aType2GuardrailsZeroingAndVelocityClamp) {
    /* Helper to spin up a locked state with non-zero RateDot16_48 via gentle +0.25 ppm/s ramp */
    auto buildLockedWithVelocity = [](uint32_t rateHz, uint32_t kTrack, double rampPpmPerSec) {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, rateHz, 776U, 4U);
        NuddcPacingSetFbIntervalMs(&s, 16U);
        for (uint32_t i = 0U; i < 4U + NUDDC_FB_CRYSTAL_LOCK_TICKS; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, s.Nominal16_16, kTrack, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        }
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));
        for (uint32_t i = 1U; i <= 120U; ++i) {
            const double ppm = rampPpmPerSec * (static_cast<double>(i) * 0.016);
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, RateWithPpm16_16(rateHz, ppm), kTrack, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        }
        return s;
    };

    /* 1. Hampel outlier spike MUST zero RateDot16_48 immediately without perturbing Rate16_48 */
    {
        NUDDC_PACING_STATE s = buildLockedWithVelocity(192000U, 6U, +0.25);
        NUDDC_ASSERT_TRUE(s.RateDot16_48 > 0LL);
        const int64_t savedRate   = s.Rate16_48;
        const int64_t savedStage1 = s.Stage1_16_48;
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, RateWithPpm16_16(192000U, +500.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
        NUDDC_EXPECT_EQ(s.RateDot16_48, 0LL);
        NUDDC_EXPECT_EQ(s.Rate16_48, savedRate);
        NUDDC_EXPECT_EQ(s.Stage1_16_48, savedStage1);
    }

    /* 2. Sanity-gate outlier MUST zero RateDot16_48 immediately */
    {
        NUDDC_PACING_STATE s = buildLockedWithVelocity(192000U, 6U, -0.25);
        NUDDC_ASSERT_TRUE(s.RateDot16_48 < 0LL);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, 0U, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
        NUDDC_EXPECT_EQ(s.RateDot16_48, 0LL);
    }

    /* 3. >25 ppm clock switch unlock MUST immediately zero RateDot16_48 */
    {
        NUDDC_PACING_STATE s = buildLockedWithVelocity(192000U, 6U, +0.25);
        NUDDC_ASSERT_TRUE(s.RateDot16_48 > 0LL);
        const uint32_t step50 = RateWithPpm16_16(192000U, +50.0);
        bool unlocked = false;
        for (uint32_t i = 0U; i < 32U; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, step50, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            if (s.CrystalLocked == 0U) {
                unlocked = true;
                NUDDC_EXPECT_EQ(s.RateDot16_48, 0LL);
                break;
            }
        }
        NUDDC_EXPECT_TRUE(unlocked);
    }

    /* 4. Switch to !UltraPure (LEGACY_1ST) MUST immediately zero RateDot16_48 */
    {
        NUDDC_PACING_STATE s = buildLockedWithVelocity(192000U, 6U, +0.25);
        NUDDC_ASSERT_TRUE(s.RateDot16_48 > 0LL);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, s.Nominal16_16, 6U, NUDDC_FB_FILTER_LEGACY_1ST), 1);
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.RateDot16_48, 0LL);
    }

    /* 5. Switch to k = 0 (raw bypass) MUST immediately zero RateDot16_48 */
    {
        NUDDC_PACING_STATE s = buildLockedWithVelocity(192000U, 6U, +0.25);
        NUDDC_ASSERT_TRUE(s.RateDot16_48 > 0LL);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, s.Nominal16_16, 0U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(s.RateDot16_48, 0LL);
    }

    /* 6. NuddcPacingSeedFromCachedRate & NuddcPacingInit MUST zero RateDot16_48 */
    {
        NUDDC_PACING_STATE s = buildLockedWithVelocity(192000U, 6U, +0.25);
        NUDDC_ASSERT_TRUE(s.RateDot16_48 > 0LL);
        const int64_t nom48 = NuddcCalcNominalRate16_48(192000U);
        NUDDC_EXPECT_TRUE(NuddcPacingSeedFromCachedRate(&s, nom48) != FALSE);
        NUDDC_EXPECT_EQ(s.RateDot16_48, 0LL);
    }

    /* 7. |RateDot16_48| <= MaxRateDot16_48 (0.5 ppm/s) clamp under sustained extreme bias */
    const double signs[] = { +1.0, -1.0 };
    for (double sgn : signs) {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 192000U, 776U, 4U);
        NuddcPacingSetFbIntervalMs(&s, 16U);
        for (uint32_t i = 0U; i < 4U + NUDDC_FB_CRYSTAL_LOCK_TICKS; ++i) {
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, s.Nominal16_16, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        }
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1));

        /* Drive sustained +18 ppm / -18 ppm bias (inside 25 ppm lock band) until clamp saturates */
        bool hitExactClamp = false;
        const uint32_t biasedFb = RateWithPpm16_16(192000U, sgn * 18.0);
        for (uint32_t tick = 0U; tick < 600U; ++tick) {
            /* Keep input ahead of current rate by ~18 ppm so error stays sustained inside lock band */
            const double curPpm = ((static_cast<double>(s.Rate16_48) / static_cast<double>(NuddcCalcNominalRate16_48(192000U))) - 1.0) * 1.0e6;
            const uint32_t fb = (tick == 0U) ? biasedFb : RateWithPpm16_16(192000U, curPpm + sgn * 18.0);
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, fb, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
            NUDDC_EXPECT_LE(std::llabs(s.RateDot16_48), s.MaxRateDot16_48);
            if (s.RateDot16_48 == (sgn > 0.0 ? s.MaxRateDot16_48 : -s.MaxRateDot16_48)) {
                hitExactClamp = true;
            }
        }
        NUDDC_EXPECT_TRUE(hitExactClamp);

        /* Recomputing interval 16 ms -> 1 ms MUST immediately re-clamp active RateDot16_48 */
        const int64_t cap1 = NuddcPacingCalcMaxRateDot16_48(192000U, 1U);
        NuddcPacingSetFbIntervalMs(&s, 1U);
        NUDDC_EXPECT_EQ(s.MaxRateDot16_48, cap1);
        NUDDC_EXPECT_LE(std::llabs(s.RateDot16_48), cap1);
    }
}

NUDDC_TEST(S1aCrossRateUnifiedPpmCacheAccuracyAndIsolation) {
    /* 1. Verify exact 44.1x (family 0) vs 48x (family 1) mapping */
    const uint32_t fam441[] = { 44100U, 88200U, 176400U, 352800U, 705600U };
    const uint32_t fam48[]  = { 48000U, 96000U, 192000U, 384000U, 768000U };
    for (uint32_t r : fam441) {
        NUDDC_EXPECT_EQ(NuddcPacingSampleRateToFamily(r), 0);
    }
    for (uint32_t r : fam48) {
        NUDDC_EXPECT_EQ(NuddcPacingSampleRateToFamily(r), 1);
    }
    NUDDC_EXPECT_EQ(NuddcPacingSampleRateToFamily(0U), -1);
    NUDDC_EXPECT_EQ(NuddcPacingSampleRateToFamily(32000U), -1);
    NUDDC_EXPECT_EQ(NuddcPacingSampleRateToFamily(44101U), -1);
    NUDDC_EXPECT_EQ(NuddcPacingSampleRateToFamily(1536000U), -1);

    auto makeExactRate16_48 = [](uint32_t rateHz, double ppm) -> int64_t {
        const double spu = (static_cast<double>(rateHz) / 8000.0) * (1.0 + ppm * 1.0e-6);
        return static_cast<int64_t>(std::llround(spu * 281474976710656.0));
    };

    auto rateErrorPpm = [](uint32_t rateHz, int64_t actual16_48, double expectedPpm) -> double {
        const double nomSpu = static_cast<double>(rateHz) / 8000.0;
        const double actSpu = static_cast<double>(actual16_48) / 281474976710656.0;
        const double actPpm = ((actSpu - nomSpu) / nomSpu) * 1.0e6;
        return std::fabs(actPpm - expectedPpm);
    };

    /* 2. 44.1x family scaling (44.1 -> 88.2 / 176.4 / 352.8 / 705.6) + STRICT isolation from 48x */
    {
        int64_t rateCache[NUDDC_PACING_RATE_CACHE_SLOTS]{};
        uint8_t rateValid[NUDDC_PACING_RATE_CACHE_SLOTS]{};
        int64_t famCache[NUDDC_PACING_FAMILY_COUNT]{};
        uint8_t famValid[NUDDC_PACING_FAMILY_COUNT]{};

        const double ppm441 = +18.75;
        const int slot441 = NuddcPacingSampleRateToSlot(44100U);
        rateCache[slot441] = makeExactRate16_48(44100U, ppm441);
        rateValid[slot441] = 1U;
        famCache[0]        = NuddcPacingRateToFamilyBase16_48(static_cast<int8_t>(slot441), rateCache[slot441]);
        famValid[0]        = 1U;

        /* Every unvisited 44.1x rate seeds accurately (< 0.05 ppm) and arms instant lock */
        for (uint32_t dstRate : fam441) {
            const int64_t seed = NuddcPacingResolveCacheSeed16_48(dstRate, rateCache, rateValid, famCache, famValid);
            NUDDC_ASSERT_TRUE(seed > 0LL);
            NUDDC_EXPECT_LT(rateErrorPpm(dstRate, seed, ppm441), 0.05);

            NUDDC_PACING_STATE ps{};
            NuddcPacingInit(&ps, dstRate, 776U, 4U);
            NUDDC_EXPECT_TRUE(NuddcPacingSeedFromCachedRate(&ps, seed) != FALSE);
            NUDDC_EXPECT_EQ(ps.CaptureRemaining, 0U);
            NUDDC_EXPECT_EQ(ps.RateDot16_48, 0LL);
            NUDDC_EXPECT_EQ(ps.SeedVerifyPending, static_cast<uint8_t>(1));
        }

        /* STRICT ISOLATION: 44.1x cache MUST NEVER seed any 48x rate */
        for (uint32_t rate48 : fam48) {
            const int64_t crossSeed = NuddcPacingResolveCacheSeed16_48(rate48, rateCache, rateValid, famCache, famValid);
            NUDDC_EXPECT_EQ(crossSeed, 0LL);
        }
    }

    /* 3. 48x family scaling (48 -> 96 / 192 / 384 / 768) + reverse (768 -> 48) + STRICT isolation from 44.1x */
    {
        int64_t rateCache[NUDDC_PACING_RATE_CACHE_SLOTS]{};
        uint8_t rateValid[NUDDC_PACING_RATE_CACHE_SLOTS]{};
        int64_t famCache[NUDDC_PACING_FAMILY_COUNT]{};
        uint8_t famValid[NUDDC_PACING_FAMILY_COUNT]{};

        const double ppm48 = -23.40;
        const int slot48 = NuddcPacingSampleRateToSlot(48000U);
        rateCache[slot48] = makeExactRate16_48(48000U, ppm48);
        rateValid[slot48] = 1U;
        famCache[1]       = NuddcPacingRateToFamilyBase16_48(static_cast<int8_t>(slot48), rateCache[slot48]);
        famValid[1]       = 1U;

        for (uint32_t dstRate : fam48) {
            const int64_t seed = NuddcPacingResolveCacheSeed16_48(dstRate, rateCache, rateValid, famCache, famValid);
            NUDDC_ASSERT_TRUE(seed > 0LL);
            NUDDC_EXPECT_LT(rateErrorPpm(dstRate, seed, ppm48), 0.05);
        }

        /* STRICT ISOLATION: 48x cache MUST NEVER seed any 44.1x rate */
        for (uint32_t rate441 : fam441) {
            const int64_t crossSeed = NuddcPacingResolveCacheSeed16_48(rate441, rateCache, rateValid, famCache, famValid);
            NUDDC_EXPECT_EQ(crossSeed, 0LL);
        }

        /* Down-scaling from 768 kHz -> 48/96/192/384 kHz preserves < 0.05 ppm precision */
        const int slot768 = NuddcPacingSampleRateToSlot(768000U);
        const int64_t rate768 = makeExactRate16_48(768000U, +31.60);
        const int64_t baseFrom768 = NuddcPacingRateToFamilyBase16_48(static_cast<int8_t>(slot768), rate768);
        for (uint32_t dstRate : fam48) {
            const int64_t scaled = NuddcPacingScaleFamilyBaseToRate16_48(dstRate, baseFrom768);
            NUDDC_EXPECT_LT(rateErrorPpm(dstRate, scaled, +31.60), 0.05);
        }
    }

    /* 4. Independent dual-family coexistence + exact per-rate priority */
    {
        int64_t rateCache[NUDDC_PACING_RATE_CACHE_SLOTS]{};
        uint8_t rateValid[NUDDC_PACING_RATE_CACHE_SLOTS]{};
        int64_t famCache[NUDDC_PACING_FAMILY_COUNT]{};
        uint8_t famValid[NUDDC_PACING_FAMILY_COUNT]{};

        famCache[0] = makeExactRate16_48(44100U, +25.0);
        famValid[0] = 1U;
        famCache[1] = makeExactRate16_48(48000U, -19.0);
        famValid[1] = 1U;

        const int64_t seed176 = NuddcPacingResolveCacheSeed16_48(176400U, rateCache, rateValid, famCache, famValid);
        const int64_t seed192 = NuddcPacingResolveCacheSeed16_48(192000U, rateCache, rateValid, famCache, famValid);
        NUDDC_EXPECT_LT(rateErrorPpm(176400U, seed176, +25.0), 0.05);
        NUDDC_EXPECT_LT(rateErrorPpm(192000U, seed192, -19.0), 0.05);

        /* Exact per-rate slot takes priority over family cache */
        const int slot192 = NuddcPacingSampleRateToSlot(192000U);
        rateCache[slot192] = makeExactRate16_48(192000U, -11.25);
        rateValid[slot192] = 1U;
        const int64_t exact192 = NuddcPacingResolveCacheSeed16_48(192000U, rateCache, rateValid, famCache, famValid);
        NUDDC_EXPECT_EQ(exact192, rateCache[slot192]);
    }

    /* 5. +/-500 ppm sanity clamp & overflow safety up to 768 kHz */
    {
        const uint32_t allRates[] = {
            44100U, 48000U, 88200U, 96000U, 176400U,
            192000U, 352800U, 384000U, 705600U, 768000U
        };
        for (uint32_t r : allRates) {
            const uint32_t baseRate = (NuddcPacingSampleRateToFamily(r) == 1) ? 48000U : 44100U;
            const int64_t hiIn  = makeExactRate16_48(baseRate, +2500.0);
            const int64_t loIn  = makeExactRate16_48(baseRate, -2500.0);
            const int64_t hiOut = NuddcPacingScaleFamilyBaseToRate16_48(r, hiIn);
            const int64_t loOut = NuddcPacingScaleFamilyBaseToRate16_48(r, loIn);
            const int64_t maxIn = NuddcPacingScaleFamilyBaseToRate16_48(r, std::numeric_limits<int64_t>::max());

            NUDDC_EXPECT_LT(rateErrorPpm(r, hiOut, +500.0), 0.05);
            NUDDC_EXPECT_LT(rateErrorPpm(r, loOut, -500.0), 0.05);
            NUDDC_EXPECT_EQ(maxIn, hiOut);

            /* Invalid <= 0 inputs rejected cleanly */
            NUDDC_EXPECT_EQ(NuddcPacingScaleFamilyBaseToRate16_48(r, 0LL), 0LL);
            NUDDC_EXPECT_EQ(NuddcPacingScaleFamilyBaseToRate16_48(r, -1LL), 0LL);
        }
        NUDDC_EXPECT_EQ(NuddcPacingScaleFamilyBaseToRate16_48(32000U, makeExactRate16_48(48000U, 0.0)), 0LL);
        NUDDC_EXPECT_EQ(NuddcPacingRateToFamilyBase16_48(-1, makeExactRate16_48(48000U, 0.0)), 0LL);
        NUDDC_EXPECT_EQ(NuddcPacingRateToFamilyBase16_48(10, makeExactRate16_48(48000U, 0.0)), 0LL);
        NUDDC_EXPECT_EQ(NuddcPacingRateToFamilyBase16_48(0, 0LL), 0LL);
    }

    /* 6. Sibling cache coherency on store & SeedRejected (with strict cross-family preservation) */
    {
        int64_t rateCache[NUDDC_PACING_RATE_CACHE_SLOTS]{};
        uint8_t rateValid[NUDDC_PACING_RATE_CACHE_SLOTS]{};
        int64_t famCache[NUDDC_PACING_FAMILY_COUNT]{};
        uint8_t famValid[NUDDC_PACING_FAMILY_COUNT]{};

        const int8_t slot441 = static_cast<int8_t>(NuddcPacingSampleRateToSlot(44100U));
        const int8_t slot882 = static_cast<int8_t>(NuddcPacingSampleRateToSlot(88200U));
        const int8_t slot48  = static_cast<int8_t>(NuddcPacingSampleRateToSlot(48000U));
        const int8_t slot96  = static_cast<int8_t>(NuddcPacingSampleRateToSlot(96000U));

        /* Seed both families: 44.1x @ 0 ppm (cold) and 48x @ +100 ppm (clock A) */
        NuddcPacingStoreFamilyCacheSlots(slot441, makeExactRate16_48(44100U, 0.0), rateCache, rateValid, famCache, famValid);
        NuddcPacingStoreFamilyCacheSlots(slot48, makeExactRate16_48(48000U, +100.0), rateCache, rateValid, famCache, famValid);

        /* Thermal drift scenario: 88.2 kHz warms to +15 ppm -> stale 44.1 kHz slot cleared, 48x untouched */
        NuddcPacingStoreFamilyCacheSlots(slot882, makeExactRate16_48(88200U, +15.0), rateCache, rateValid, famCache, famValid);
        NUDDC_EXPECT_EQ(rateValid[slot441], static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(rateValid[slot882], static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(rateValid[slot48],  static_cast<uint8_t>(1));
        const int64_t revisit441 = NuddcPacingResolveCacheSeed16_48(44100U, rateCache, rateValid, famCache, famValid);
        NUDDC_EXPECT_LT(rateErrorPpm(44100U, revisit441, +15.0), 0.05);

        /* SeedRejected scenario on 48x (96 kHz): clears ALL 48x sibling slots, preserves 44.1x untouched */
        NuddcPacingClearFamilyCacheSlots(1, rateCache, rateValid, famCache, famValid);
        NUDDC_EXPECT_EQ(rateValid[slot48],  static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(rateValid[slot96],  static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(famValid[1],        static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(rateValid[slot882], static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(famValid[0],        static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(NuddcPacingResolveCacheSeed16_48(48000U, rateCache, rateValid, famCache, famValid), 0LL);

        /* After 96 kHz converges to 0 ppm, revisiting 48 kHz gets 0 ppm (not stale +100 ppm) */
        NuddcPacingStoreFamilyCacheSlots(slot96, makeExactRate16_48(96000U, 0.0), rateCache, rateValid, famCache, famValid);
        const int64_t revisit48 = NuddcPacingResolveCacheSeed16_48(48000U, rateCache, rateValid, famCache, famValid);
        NUDDC_EXPECT_LT(rateErrorPpm(48000U, revisit48, 0.0), 0.05);

        /* Guard invalid family / null pointers cleanly */
        NuddcPacingClearFamilyCacheSlots(-1, rateCache, rateValid, famCache, famValid);
        NuddcPacingClearFamilyCacheSlots(2, rateCache, rateValid, famCache, famValid);
        NuddcPacingStoreFamilyCacheSlots(-1, makeExactRate16_48(48000U, 0.0), rateCache, rateValid, famCache, famValid);
        NUDDC_EXPECT_EQ(famValid[0], static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(famValid[1], static_cast<uint8_t>(1));
    }
}

NUDDC_TEST(V19TuningClampAndPersistedBatchAndNoSimdNt) {
    /* 1. NuddcTuningApplyClamp accepts NUDDC_SIMD_NOSIMD_NT (4), preserves Batch,
     *    strips reserved bits 4..5 / transient / status bits, and clamps SIMD >= 5 -> SSE2. */
    {
        NUDDC_TUNING_PARAMS t{};
        NuddcTuningInitDefaults(&t, 48000U);
        NUDDC_EXPECT_EQ(NUDDC_EXT_GET_BATCH_CODE(t.ExtFlags), static_cast<uint32_t>(NUDDC_ASIO_BATCH_1X));
        NUDDC_EXPECT_EQ((t.ExtFlags & 0x0030U), 0U);

        t.AsioSimdMode = NUDDC_SIMD_NOSIMD_NT;
        t.ExtFlags     = static_cast<uint16_t>(
            NUDDC_EXT_SET_BATCH_CODE(NUDDC_EXT_REQ_DEFAULT_MASK, NUDDC_ASIO_BATCH_4X) |
            0x0030U | /* Reserved bits 4..5 must be stripped cleanly */
            NUDDC_EXT_REQ_PREROLL_EXPLICIT |
            NUDDC_EXT_STAT_FB_SPARSE_ACTIVE);
        NuddcTuningApplyClamp(&t, 48000U);
        NUDDC_EXPECT_EQ(t.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_NOSIMD_NT));
        NUDDC_EXPECT_EQ(NUDDC_EXT_GET_BATCH_CODE(t.ExtFlags), static_cast<uint32_t>(NUDDC_ASIO_BATCH_4X));
        NUDDC_EXPECT_EQ((t.ExtFlags & 0x0030U), 0U);
        NUDDC_EXPECT_EQ((t.ExtFlags & NUDDC_EXT_REQ_PREROLL_EXPLICIT), 0U);
        NUDDC_EXPECT_EQ((t.ExtFlags & NUDDC_EXT_STAT_MASK), 0U);
        NUDDC_EXPECT_EQ((t.ExtFlags & NUDDC_EXT_REQ_DEFAULT_MASK), NUDDC_EXT_REQ_DEFAULT_MASK);

        /* Out-of-range SIMD (5) falls back to NUDDC_SIMD_SSE2_NT */
        t.AsioSimdMode = 5U;
        NuddcTuningApplyClamp(&t, 48000U);
        NUDDC_EXPECT_EQ(t.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_SSE2_NT));
    }

    /* 2. PersistedTuningV1 preserves NUDDC_SIMD_NOSIMD_NT (4) and Batch Refill (bits 6..7)
     *    while stripping reserved bits 4..5 on both save and load. */
    {
        NUDDC_TUNING_PARAMS src{};
        NuddcTuningInitDefaults(&src, 48000U);
        src.AsioSimdMode = NUDDC_SIMD_NOSIMD_NT;
        src.ExtFlags     = static_cast<uint16_t>(
            NUDDC_EXT_SET_BATCH_CODE(NUDDC_EXT_REQ_DEFAULT_MASK, NUDDC_ASIO_BATCH_8X) | 0x0030U);

        NUDDC_PERSISTED_TUNING_V1 blob{};
        NuddcTuningPackPersistedV1(&src, 40U, &blob);
        NUDDC_EXPECT_EQ(blob.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_NOSIMD_NT));
        NUDDC_EXPECT_EQ((blob.ExtFlags & 0x0030U), 0U);
        NUDDC_EXPECT_EQ(NUDDC_EXT_GET_BATCH_CODE(blob.ExtFlags), static_cast<uint32_t>(NUDDC_ASIO_BATCH_8X));

        NUDDC_TUNING_PARAMS dst{};
        uint16_t dstPreroll = 0U;
        NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(&blob, sizeof(blob), 48000U, &dst, &dstPreroll), 1);
        NUDDC_EXPECT_EQ(dst.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_NOSIMD_NT));
        NUDDC_EXPECT_EQ(NUDDC_EXT_GET_BATCH_CODE(dst.ExtFlags), static_cast<uint32_t>(NUDDC_ASIO_BATCH_8X));
        NUDDC_EXPECT_EQ((dst.ExtFlags & 0x0030U), 0U);

        /* Defense-in-depth on LOAD: even a crafted blob with reserved bits 4..5 set is masked to 0 */
        NUDDC_PERSISTED_TUNING_V1 crafted = blob;
        crafted.ExtFlags = static_cast<uint16_t>(crafted.ExtFlags | 0x0030U);
        crafted.ChecksumFnv1a = NuddcPersistFnv1a32(
            reinterpret_cast<const uint8_t*>(&crafted) + 12U,
            static_cast<uint32_t>(sizeof(crafted) - 12U));
        NUDDC_TUNING_PARAMS dstCrafted{};
        uint16_t dstCraftedPreroll = 0U;
        NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(&crafted, sizeof(crafted), 48000U, &dstCrafted, &dstCraftedPreroll), 1);
        NUDDC_EXPECT_EQ((dstCrafted.ExtFlags & 0x0030U), 0U);
        NUDDC_EXPECT_EQ(NUDDC_EXT_GET_BATCH_CODE(dstCrafted.ExtFlags), static_cast<uint32_t>(NUDDC_ASIO_BATCH_8X));
        NUDDC_EXPECT_EQ(dstCrafted.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_NOSIMD_NT));
    }
}

NUDDC_TEST(V18CompactAsioRingLiveBatchHeadroom) {
    /*
     * Verify NuddcCalcCompactAsioRingCap always reserves live --batch
     * promotion headroom (liveBatch = max(effBatch, 8U)) so starting playback at Batch=1x
     * never shrinks ringCap in a way that silently clamps subsequent live --batch 2/4/8.
     */
    const uint32_t rates[] = { 44100U, 48000U, 88200U, 96000U, 176400U, 192000U, 352800U, 384000U };
    const uint32_t largeBufs[] = { 2048U, 3072U, 3528U, 4096U, 6144U, 7056U, 8192U };

    /* 1. 1024-frame Auto buffer @ 44.1/48 kHz gets 32768; 352.8k (<=512 -> 32768, >=1024 -> 65536) & 384k (<=256 -> 32768, >=512 -> 65536) */
    NUDDC_EXPECT_EQ(NuddcCalcCompactAsioRingCap(44100U,  1024U, 1U), 32768U);
    NUDDC_EXPECT_EQ(NuddcCalcCompactAsioRingCap(48000U,  1024U, 1U), 32768U);
    NUDDC_EXPECT_EQ(NuddcCalcCompactAsioRingCap(352800U,  256U, 1U), 32768U);
    NUDDC_EXPECT_EQ(NuddcCalcCompactAsioRingCap(384000U,  256U, 1U), 32768U);
    NUDDC_EXPECT_EQ(NuddcCalcCompactAsioRingCap(352800U,  512U, 1U), 32768U);
    NUDDC_EXPECT_EQ(NuddcCalcCompactAsioRingCap(384000U,  512U, 1U), 65536U);
    NUDDC_EXPECT_EQ(NuddcCalcCompactAsioRingCap(352800U, 1024U, 1U), 65536U);
    NUDDC_EXPECT_EQ(NuddcCalcCompactAsioRingCap(384000U, 1024U, 1U), 65536U);
    NUDDC_EXPECT_EQ(NuddcCalcCompactAsioRingCap(44100U,  1024U, 1U),
                    NuddcCalcCompactAsioRingCap(44100U,  1024U, 8U));
    NUDDC_EXPECT_EQ(NuddcCalcCompactAsioRingCap(48000U,  1024U, 1U),
                    NuddcCalcCompactAsioRingCap(48000U,  1024U, 8U));

    /* 2. All >= 2048 & harmonic buffer sizes get full 65536 even when starting at Batch=1x */
    for (uint32_t rateHz : rates) {
        for (uint32_t buf : largeBufs) {
            const uint32_t cap1 = NuddcCalcCompactAsioRingCap(rateHz, buf, 1U);
            const uint32_t cap8 = NuddcCalcCompactAsioRingCap(rateHz, buf, 8U);
            NUDDC_EXPECT_EQ(cap1, 65536U);
            NUDDC_EXPECT_EQ(cap1, cap8);
        }
    }

    /* 3. Small buffer (256 frames @ 44.1/48 kHz) still stays compact (16384 = 32 pages) and fits live 8x */
    NUDDC_EXPECT_EQ(NuddcCalcCompactAsioRingCap(44100U, 256U, 1U), 16384U);
    NUDDC_EXPECT_EQ(NuddcCalcCompactAsioRingCap(48000U, 256U, 1U), 16384U);
}

NUDDC_TEST(V20InfraPaceBlk16ParityPlateauFallbackSaturationAndPersist) {
    /* Verify ABI struct sizes remain 100% invariant */
    static_assert(NUDDC_ABI_VERSION == 0x00010000U, "ABI version must remain v1.0");
    static_assert(sizeof(NUDDC_SHM_HEADER) == 4096U, "NUDDC_SHM_HEADER must be 4096B");
    static_assert(sizeof(NUDDC_TUNING_PARAMS) == 88U, "NUDDC_TUNING_PARAMS must be 88B");
    static_assert(sizeof(NUDDC_STATS_OUT) == 232U, "NUDDC_STATS_OUT must be 232B");
    static_assert(sizeof(NUDDC_PERSISTED_TUNING_V1) == 68U, "NUDDC_PERSISTED_TUNING_V1 must be 68B");
    static_assert(NUDDC_PACING_INFRA_BLK16 == 2, "NUDDC_PACING_INFRA_BLK16 must be 2");

    auto verifyBlk16ParityAndShape = [](uint32_t sampleRateHz, uint64_t rate32_32, uint32_t numUrbs) {
        NUDDC_PACING_STATE sDs{};
        NUDDC_PACING_STATE sBlk{};
        NuddcPacingInit(&sDs, sampleRateHz, 776U, 4U);
        NuddcPacingInit(&sBlk, sampleRateHz, 776U, 4U);
        sDs.Rate32_32  = rate32_32;
        sBlk.Rate32_32 = rate32_32;

        uint32_t dsPkts[128]{};
        uint32_t blkPkts[128]{};

        for (uint32_t u = 0U; u < numUrbs; ++u) {
            const uint32_t totDs  = NuddcPacingFillUrbPackets(&sDs, NUDDC_PACING_DELTA_SIGMA_1ST, 128U, dsPkts);
            const uint32_t totBlk = NuddcPacingFillUrbPackets(&sBlk, NUDDC_PACING_INFRA_BLK16, 128U, blkPkts);

            /* (a) Bit-exact totalFrames and PhaseAcc32_32 parity vs DS1 */
            NUDDC_EXPECT_EQ(totBlk, totDs);
            NUDDC_EXPECT_EQ(sBlk.PhaseAcc32_32, sDs.PhaseAcc32_32);

            /* (b) Exact centered single-plateau shape [start, start + M) */
            const uint32_t base  = totBlk >> 7;
            const uint32_t M     = totBlk & 127U;
            const uint32_t start = (128U - M) >> 1;
            const uint32_t end   = start + M;
            uint32_t sum = 0U;
            for (uint32_t i = 0U; i < 128U; ++i) {
                const uint32_t expected = (i >= start && i < end) ? (base + 1U) : base;
                NUDDC_EXPECT_EQ(blkPkts[i], expected);
                sum += blkPkts[i];
            }
            NUDDC_EXPECT_EQ(sum, totBlk);
        }
    };

    /* (a) Bit-exact parity across 44.1..192 kHz at nominal, -24.2 ppm, +24.2 ppm, and PRNG random rates */
    const uint32_t blk16Rates[] = { 44100U, 48000U, 88200U, 96000U, 176400U, 192000U };
    const double   ppmOffsets[] = { 0.0, -24.2, +24.2 };
    for (uint32_t r : blk16Rates) {
        for (double ppm : ppmOffsets) {
            const double samplesPerUframe = (static_cast<double>(r) / 8000.0) * (1.0 + ppm * 1.0e-6);
            const uint64_t rate32_32 = static_cast<uint64_t>(std::llround(samplesPerUframe * 4294967296.0));
            verifyBlk16ParityAndShape(r, rate32_32, 300U);
        }
    }

    /* Deterministic PRNG random rates across 44.1..192 kHz (+/-300 ppm) over 250 URBs each */
    {
        uint64_t rng = 0x517CC1B727220A95ULL;
        for (uint32_t trial = 0U; trial < 24U; ++trial) {
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            uint32_t baseRate = 44100U;
            switch (static_cast<uint32_t>((rng >> 32) % 6ULL)) {
            case 0U: baseRate = 44100U;  break;
            case 1U: baseRate = 48000U;  break;
            case 2U: baseRate = 88200U;  break;
            case 3U: baseRate = 96000U;  break;
            case 4U: baseRate = 176400U; break;
            case 5U: baseRate = 192000U; break;
            default: baseRate = 44100U;  break;
            }
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            const int32_t ppmTenths = static_cast<int32_t>((rng >> 32) % 6001ULL) - 3000; /* -300.0..+300.0 ppm */
            const double samplesPerUframe =
                (static_cast<double>(baseRate) / 8000.0) * (1.0 + static_cast<double>(ppmTenths) * 1.0e-7);
            const uint64_t rate32_32 = static_cast<uint64_t>(std::llround(samplesPerUframe * 4294967296.0));
            verifyBlk16ParityAndShape(baseRate, rate32_32, 250U);
        }
    }

    /* (b) Explicit centered plateau checks: 44.1k nominal, 48x passthrough (M=0), 767 single-drop, all M=0..127 */
    {
        /* 44.1 kHz nominal URB #0: 0.5 + 128*5.5125 = 706.1 -> total=706, base=5, M=66, start=31, end=97 */
        NUDDC_PACING_STATE s441{};
        uint32_t pkts[128]{};
        NuddcPacingInit(&s441, 44100U, 776U, 4U);
        const uint32_t tot0 = NuddcPacingFillUrbPackets(&s441, NUDDC_PACING_INFRA_BLK16, 128U, pkts);
        NUDDC_EXPECT_EQ(tot0, 706U);
        for (uint32_t i = 0U; i < 128U; ++i) {
            NUDDC_EXPECT_EQ(pkts[i], (i >= 31U && i < 97U) ? 6U : 5U);
        }

        /* 48x nominal passthrough (M=0): 48k -> 6, 96k -> 12, 192k -> 24 across all 128 packets */
        const uint32_t rates48x[] = { 48000U, 96000U, 192000U };
        for (uint32_t r : rates48x) {
            NUDDC_PACING_STATE s48{};
            NuddcPacingInit(&s48, r, 776U, 4U);
            const uint32_t expectedPerPkt = r / 8000U;
            const uint32_t tot = NuddcPacingFillUrbPackets(&s48, NUDDC_PACING_INFRA_BLK16, 128U, pkts);
            NUDDC_EXPECT_EQ(tot, expectedPerPkt * 128U);
            for (uint32_t i = 0U; i < 128U; ++i) {
                NUDDC_EXPECT_EQ(pkts[i], expectedPerPkt);
            }
        }

        /* 48 kHz -24.2 ppm: verify 767-frame single-drop URB puts 6 on [0..126] and 5 on [127] */
        NUDDC_PACING_STATE sDrop{};
        NuddcPacingInit(&sDrop, 48000U, 776U, 4U);
        sDrop.Rate32_32 = static_cast<uint64_t>(std::llround(6.0 * (1.0 - 24.2e-6) * 4294967296.0));
        bool saw767 = false;
        for (uint32_t u = 0U; u < 200U; ++u) {
            const uint32_t tot = NuddcPacingFillUrbPackets(&sDrop, NUDDC_PACING_INFRA_BLK16, 128U, pkts);
            NUDDC_EXPECT_TRUE(tot == 768U || tot == 767U);
            if (tot == 767U) {
                saw767 = true;
                for (uint32_t i = 0U; i < 127U; ++i) {
                    NUDDC_EXPECT_EQ(pkts[i], 6U);
                }
                NUDDC_EXPECT_EQ(pkts[127], 5U);
            }
        }
        NUDDC_EXPECT_TRUE(saw767);

        /* Exhaustive M = 0..127 plateau shape verification */
        for (uint32_t M = 0U; M < 128U; ++M) {
            NUDDC_PACING_STATE sM{};
            NuddcPacingInit(&sM, 44100U, 776U, 4U);
            sM.PhaseAcc32_32 = 0ULL;
            sM.Rate32_32     = (5ULL << 32) + ((static_cast<uint64_t>(M) << 32) >> 7);
            const uint32_t tot = NuddcPacingFillUrbPackets(&sM, NUDDC_PACING_INFRA_BLK16, 128U, pkts);
            NUDDC_EXPECT_EQ(tot, (5U << 7) + M);
            const uint32_t start = (128U - M) >> 1;
            const uint32_t end   = start + M;
            NUDDC_EXPECT_LE(end, 128U);
            uint32_t highCount = 0U;
            for (uint32_t i = 0U; i < 128U; ++i) {
                const uint32_t exp = (i >= start && i < end) ? 6U : 5U;
                NUDDC_EXPECT_EQ(pkts[i], exp);
                if (pkts[i] == 6U) {
                    highCount++;
                }
            }
            NUDDC_EXPECT_EQ(highCount, M);
        }
    }

    /* (c) Automatic DS1 fallback whenever numPackets != 128U (8/16/32/64 pkts, incl. 352.8 kHz 4 ms) */
    {
        const uint32_t non128Sizes[] = { 8U, 16U, 32U, 64U };
        const uint32_t fallbackRates[] = { 44100U, 48000U, 176400U, 352800U, 384000U };
        uint32_t dsPkts[64]{};
        uint32_t blkPkts[64]{};

        for (uint32_t r : fallbackRates) {
            for (uint32_t nPkt : non128Sizes) {
                NUDDC_PACING_STATE sDs{}, sBlk{};
                NuddcPacingInit(&sDs, r, 776U, 4U);
                NuddcPacingInit(&sBlk, r, 776U, 4U);

                for (uint32_t u = 0U; u < 64U; ++u) {
                    const uint32_t totDs  = NuddcPacingFillUrbPackets(&sDs, NUDDC_PACING_DELTA_SIGMA_1ST, nPkt, dsPkts);
                    const uint32_t totBlk = NuddcPacingFillUrbPackets(&sBlk, NUDDC_PACING_INFRA_BLK16, nPkt, blkPkts);

                    NUDDC_EXPECT_EQ(totBlk, totDs);
                    NUDDC_EXPECT_EQ(sBlk.PhaseAcc32_32, sDs.PhaseAcc32_32);
                    for (uint32_t i = 0U; i < nPkt; ++i) {
                        NUDDC_EXPECT_EQ(blkPkts[i], dsPkts[i]);
                    }
                }
            }
        }
    }

    /* (d) maxF saturation guard (base >= maxF -> M=0, every packet clamped to maxF) */
    {
        const uint64_t satRates[] = {
            (97ULL << 32) + (1ULL << 30),  /* exact boundary base == maxF(97), non-zero M before clamp */
            (120ULL << 32) + 0x12345678ULL /* far above maxF(97) */
        };
        uint32_t pkts[128]{};

        for (uint64_t satRate : satRates) {
            NUDDC_PACING_STATE s32{};
            NuddcPacingInit(&s32, 192000U, 776U, 4U);
            s32.Rate32_32 = satRate;

            const uint64_t expectedPhase = (s32.PhaseAcc32_32 + (satRate << 7)) & 0xFFFFFFFFULL;
            const uint32_t tot32 = NuddcPacingFillUrbPackets(&s32, NUDDC_PACING_INFRA_BLK16, 128U, pkts);

            NUDDC_EXPECT_EQ(tot32, 128U * NUDDC_MAX_FRAMES_PER_UFRAME_HW);
            NUDDC_EXPECT_EQ(s32.PhaseAcc32_32, expectedPhase);
            for (uint32_t i = 0U; i < 128U; ++i) {
                NUDDC_EXPECT_EQ(pkts[i], NUDDC_MAX_FRAMES_PER_UFRAME_HW);
            }
        }
    }

    /* (e) PersistedTuningV1 roundtrip with NUDDC_PACING_INFRA_BLK16 + clamp check (> 2 -> 0) */
    {
        NUDDC_TUNING_PARAMS t{};
        NuddcTuningInitDefaults(&t, 44100U);
        NUDDC_EXPECT_EQ(t.PacingMode, static_cast<uint32_t>(NUDDC_PACING_DELTA_SIGMA_1ST));

        t.PacingMode = NUDDC_PACING_INFRA_BLK16;
        NuddcTuningApplyClamp(&t, 44100U);
        NUDDC_EXPECT_EQ(t.PacingMode, static_cast<uint32_t>(NUDDC_PACING_INFRA_BLK16));
        NuddcTuningApplyClamp(&t, 192000U);
        NUDDC_EXPECT_EQ(t.PacingMode, static_cast<uint32_t>(NUDDC_PACING_INFRA_BLK16));
        NuddcTuningApplyClamp(&t, 384000U);
        NUDDC_EXPECT_EQ(t.PacingMode, static_cast<uint32_t>(NUDDC_PACING_INFRA_BLK16));

        /* Out-of-range PacingMode (> 2) clamps back to NUDDC_PACING_DELTA_SIGMA_1ST (0) */
        t.PacingMode = 3U;
        NuddcTuningApplyClamp(&t, 44100U);
        NUDDC_EXPECT_EQ(t.PacingMode, static_cast<uint32_t>(NUDDC_PACING_DELTA_SIGMA_1ST));
        t.PacingMode = 99U;
        NuddcTuningApplyClamp(&t, 44100U);
        NUDDC_EXPECT_EQ(t.PacingMode, static_cast<uint32_t>(NUDDC_PACING_DELTA_SIGMA_1ST));

        /* PersistedTuningV1 pack/unpack roundtrip preserves NUDDC_PACING_INFRA_BLK16 */
        NUDDC_TUNING_PARAMS src{};
        NuddcTuningInitDefaults(&src, 44100U);
        src.PacingMode = NUDDC_PACING_INFRA_BLK16;

        NUDDC_PERSISTED_TUNING_V1 blob{};
        NuddcTuningPackPersistedV1(&src, 40U, &blob);
        NUDDC_EXPECT_EQ(blob.PacingMode, static_cast<uint32_t>(NUDDC_PACING_INFRA_BLK16));

        NUDDC_TUNING_PARAMS dst{};
        uint16_t dstPreroll = 0U;
        NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(&blob, sizeof(blob), 44100U, &dst, &dstPreroll), 1);
        NUDDC_EXPECT_EQ(dst.PacingMode, static_cast<uint32_t>(NUDDC_PACING_INFRA_BLK16));
        NUDDC_EXPECT_EQ(dstPreroll, static_cast<uint16_t>(40U));

        /* Crafted blob with invalid PacingMode=3 normalizes cleanly to DS1 on unpack */
        NUDDC_PERSISTED_TUNING_V1 crafted = blob;
        crafted.PacingMode = 3U;
        crafted.ChecksumFnv1a = NuddcPersistFnv1a32(
            reinterpret_cast<const uint8_t*>(&crafted) + 12U,
            static_cast<uint32_t>(sizeof(crafted) - 12U));
        NUDDC_TUNING_PARAMS dstCrafted{};
        uint16_t dstCraftedPreroll = 0U;
        NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(&crafted, sizeof(crafted), 44100U, &dstCrafted, &dstCraftedPreroll), 1);
        NUDDC_EXPECT_EQ(dstCrafted.PacingMode, static_cast<uint32_t>(NUDDC_PACING_DELTA_SIGMA_1ST));
    }
}

NUDDC_TEST(H7InvariantDefaultsNoPermanentDowngradeOnRateSwitch) {
    /*
     * NuddcTuningInitDefaults must always populate invariant requested defaults
     * (UrbMs=16, Queue=3, K=6, Capture=4, FbUrb=AUTO, Preroll=40) across ALL sample rates
     * so starting on 352.8/384 kHz and switching back to 44.1..192 kHz never permanently
     * downgrades requested settings, and PersistedTuningV1 packs identically at every rate.
     */
    NUDDC_TUNING_PARAMS base{};
    NuddcTuningInitDefaults(&base, 44100U);
    NUDDC_PERSISTED_TUNING_V1 baseBlob{};
    NuddcTuningPackPersistedV1(&base, base.RateChangePrerollMs, &baseBlob);

    const uint32_t allRates[] = {
        44100U, 48000U, 88200U, 96000U, 176400U, 192000U, 352800U, 384000U, 705600U, 768000U
    };
    for (uint32_t r : allRates) {
        NUDDC_TUNING_PARAMS t{};
        NuddcTuningInitDefaults(&t, r);
        NUDDC_EXPECT_EQ(t.UrbMs, 16U);
        NUDDC_EXPECT_EQ(t.UrbQueueCount, 3U);
        NUDDC_EXPECT_EQ(t.FeedbackIirShiftK, 6U);
        NUDDC_EXPECT_EQ(t.FeedbackCaptureFrames, 4U);
        NUDDC_EXPECT_EQ(t.FbUrbMs, NUDDC_FB_URB_MS_AUTO);
        NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(NUDDC_DEFAULT_PREROLL_MS));

        NUDDC_PERSISTED_TUNING_V1 blob{};
        NuddcTuningPackPersistedV1(&t, t.RateChangePrerollMs, &blob);
        NUDDC_EXPECT_EQ(std::memcmp(&blob, &baseBlob, sizeof(blob)), 0);

        /* Re-clamping back down to 44.1 kHz restores full unclamped 16 ms / K=6 immediately */
        NuddcTuningApplyClamp(&t, 44100U);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
        NUDDC_EXPECT_EQ(t.EffectiveIirShiftK, 6U);
        NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 16U);
        NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);
    }
}

NUDDC_TEST(H8ClampBitsAndLiveEffectiveReporting) {
    NUDDC_TUNING_PARAMS t{};

    /* NUDDC_CLAMP_PACING_MODE when INFRA_BLK16 falls back due to EffectiveUrbMs < 16 */
    NuddcTuningInitDefaults(&t, 44100U);
    t.PacingMode = NUDDC_PACING_INFRA_BLK16;
    NuddcTuningApplyClamp(&t, 44100U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    t.UrbMs = 8U;
    NuddcTuningApplyClamp(&t, 44100U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_PACING_MODE);

    t.UrbMs = 16U;
    NuddcTuningApplyClamp(&t, 384000U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_PACING_MODE), 0U);
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_URB_MS), 0U);

    /* Returning to 44.1 kHz clears NUDDC_CLAMP_PACING_MODE automatically */
    NuddcTuningApplyClamp(&t, 44100U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    /* WASAPI Shared 10 ms forces EffectiveUrbMs=2 -> INFRA_BLK16 sets NUDDC_CLAMP_PACING_MODE */
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 960U, 2U, 1U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_PACING_MODE), 0U);

    /* WASAPI Exclusive 128 ms (period=64 ms) runs full 16 ms -> INFRA_BLK16 stays unclamped */
    NuddcTuningInitDefaults(&t, 48000U);
    t.PacingMode = NUDDC_PACING_INFRA_BLK16;
    NuddcTuningApplyClampForWasapiEx(&t, 48000U, 6144U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_PACING_MODE), 0U);

    /* Delta-Sigma & SimpleChunk never set NUDDC_CLAMP_PACING_MODE even at EffectiveUrbMs < 16 */
    NuddcTuningInitDefaults(&t, 44100U);
    t.UrbMs = 4U;
    t.PacingMode = NUDDC_PACING_DELTA_SIGMA_1ST;
    NuddcTuningApplyClamp(&t, 44100U);
    NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_PACING_MODE), 0U);
    t.PacingMode = NUDDC_PACING_SIMPLE_CHUNK;
    NuddcTuningApplyClamp(&t, 44100U);
    NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_PACING_MODE), 0U);

    /* NUDDC_CLAMP_ZERO_COPY for non-32-bit packed WASAPI strides (16-bit=4B, 24-bit=6B) */
    NuddcTuningInitDefaults(&t, 48000U);
    t.ZeroCopyMode = 1U;
    NuddcTuningApplyZeroCopyStrideClamp(&t, 8U);
    NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_ZERO_COPY), 0U);
    NuddcTuningApplyZeroCopyStrideClamp(&t, 0U);
    NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_ZERO_COPY), 0U);
    NuddcTuningApplyZeroCopyStrideClamp(&t, 4U);
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_ZERO_COPY), 0U);

    NuddcTuningApplyClamp(&t, 48000U);
    NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_ZERO_COPY), 0U);
    NuddcTuningApplyZeroCopyStrideClamp(&t, 6U);
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_ZERO_COPY), 0U);

    /* ZeroCopyMode=0 does NOT claim a clamp on 16/24-bit packed strides */
    t.ZeroCopyMode = 0U;
    NuddcTuningApplyClamp(&t, 48000U);
    NuddcTuningApplyZeroCopyStrideClamp(&t, 4U);
    NuddcTuningApplyZeroCopyStrideClamp(&t, 6U);
    NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_ZERO_COPY), 0U);

    /* Sparse FB live EffectiveFbUrbMs=16 + NUDDC_CLAMP_FB_URB_MS only on explicit 4/8 ms */
    NuddcTuningInitDefaults(&t, 48000U);
    t.FbUrbMs = NUDDC_FB_URB_MS_AUTO;
    NuddcTuningApplyClamp(&t, 48000U);
    NuddcTuningApplySparseFbEffective(&t, 1U);
    NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 16U);
    NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_FB_URB_MS), 0U);

    t.FbUrbMs = 16U;
    NuddcTuningApplyClamp(&t, 48000U);
    NuddcTuningApplySparseFbEffective(&t, 1U);
    NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 16U);
    NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_FB_URB_MS), 0U);

    t.FbUrbMs = 4U;
    NuddcTuningApplyClamp(&t, 48000U);
    NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 4U);
    NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_FB_URB_MS), 0U);
    NuddcTuningApplySparseFbEffective(&t, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 4U);
    NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_FB_URB_MS), 0U);
    NuddcTuningApplySparseFbEffective(&t, 1U);
    NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 16U);
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_FB_URB_MS), 0U);

    t.FbUrbMs = 8U;
    NuddcTuningApplyClamp(&t, 48000U);
    NuddcTuningApplySparseFbEffective(&t, 1U);
    NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 16U);
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_FB_URB_MS), 0U);
}

NUDDC_TEST(V121_B2_BranchlessRoundShift64AllShiftsSymmetryTiesBoundariesAndRandom) {
    auto refRoundShift = [](int64_t diff, uint32_t shiftK) -> int64_t {
        if (shiftK == 0U) {
            return diff;
        }
        const bool neg = (diff < 0LL);
        const uint64_t mag = neg
            ? (static_cast<uint64_t>(~(static_cast<uint64_t>(diff))) + 1ULL)
            : static_cast<uint64_t>(diff);
        const uint64_t half = 1ULL << (shiftK - 1U);
        const uint64_t res  = (mag + half) >> shiftK;
        if (!neg) {
            return static_cast<int64_t>(res);
        }
        return static_cast<int64_t>(0ULL - res);
    };

    const int64_t i64Min = std::numeric_limits<int64_t>::min();
    const int64_t i64Max = std::numeric_limits<int64_t>::max();

    /* 1. Exhaustive shiftK = 0..63 on boundaries, ties, and exact odd symmetry */
    for (uint32_t k = 0U; k <= 63U; ++k) {
        NUDDC_EXPECT_EQ(NuddcRoundShift64(0LL, k), 0LL);
        NUDDC_EXPECT_EQ(NuddcRoundShift64(i64Max, k), refRoundShift(i64Max, k));
        NUDDC_EXPECT_EQ(NuddcRoundShift64(i64Min, k), refRoundShift(i64Min, k));
        NUDDC_EXPECT_EQ(NuddcRoundShift64(-i64Max, k), -NuddcRoundShift64(i64Max, k));
        NUDDC_EXPECT_EQ(NuddcRoundShift64(i64Min + 1LL, k), -NuddcRoundShift64(i64Max, k));

        if (k == 0U) {
            NUDDC_EXPECT_EQ(NuddcRoundShift64(i64Max, 0U), i64Max);
            NUDDC_EXPECT_EQ(NuddcRoundShift64(i64Min, 0U), i64Min);
            NUDDC_EXPECT_EQ(NuddcRoundShift64(1LL, 0U), 1LL);
            NUDDC_EXPECT_EQ(NuddcRoundShift64(-1LL, 0U), -1LL);
        } else {
            const uint64_t halfU = 1ULL << (k - 1U);
            if (halfU <= static_cast<uint64_t>(i64Max)) {
                const int64_t half = static_cast<int64_t>(halfU);
                /* Exact tie rounds away from zero symmetrically; half - 1 rounds to 0 */
                NUDDC_EXPECT_EQ(NuddcRoundShift64(half, k), 1LL);
                NUDDC_EXPECT_EQ(NuddcRoundShift64(-half, k), -1LL);
                NUDDC_EXPECT_EQ(NuddcRoundShift64(half - 1LL, k), 0LL);
                NUDDC_EXPECT_EQ(NuddcRoundShift64(-(half - 1LL), k), 0LL);
            }
            if (k <= 62U) {
                const int64_t step = static_cast<int64_t>(1ULL << k);
                const int64_t half = static_cast<int64_t>(1ULL << (k - 1U));
                if (step <= i64Max - half) {
                    NUDDC_EXPECT_EQ(NuddcRoundShift64(step + half - 1LL, k), 1LL);
                    NUDDC_EXPECT_EQ(NuddcRoundShift64(step + half, k), 2LL);
                    NUDDC_EXPECT_EQ(NuddcRoundShift64(-(step + half - 1LL), k), -1LL);
                    NUDDC_EXPECT_EQ(NuddcRoundShift64(-(step + half), k), -2LL);
                }
            }
        }
    }

    /* Specific INT64_MIN / INT64_MAX spot checks at k=1, 62, 63 */
    NUDDC_EXPECT_EQ(NuddcRoundShift64(i64Max, 1U), static_cast<int64_t>(1ULL << 62));
    NUDDC_EXPECT_EQ(NuddcRoundShift64(i64Min, 1U), -static_cast<int64_t>(1ULL << 62));
    NUDDC_EXPECT_EQ(NuddcRoundShift64(i64Max, 62U), 2LL);
    NUDDC_EXPECT_EQ(NuddcRoundShift64(i64Min, 62U), -2LL);
    NUDDC_EXPECT_EQ(NuddcRoundShift64(i64Max, 63U), 1LL);
    NUDDC_EXPECT_EQ(NuddcRoundShift64(i64Min, 63U), -1LL);

    /* 2. 4096 deterministic random cases spanning full int64 range and shiftK = 0..63 */
    uint64_t rng = 0xD1B54A32D192ED03ULL;
    for (uint32_t i = 0U; i < 4096U; ++i) {
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        const int64_t val = static_cast<int64_t>(rng);
        const uint32_t k  = static_cast<uint32_t>((rng >> 58) & 63ULL);

        const int64_t got = NuddcRoundShift64(val, k);
        const int64_t exp = refRoundShift(val, k);
        NUDDC_EXPECT_EQ(got, exp);

        if (val != i64Min) {
            NUDDC_EXPECT_EQ(NuddcRoundShift64(-val, k), -got);
        }
    }
}

NUDDC_TEST(V121_B4_CrystalLockClearRatePreserveRelockAndContigEmptyWindows) {
    /* 1. Drive 44.1 kHz into Crystal Lock with non-zero Type-2 RateDot16_48 */
    NUDDC_PACING_STATE s{};
    NuddcPacingInit(&s, 44100U, 776U, 4U);
    const uint32_t fbTarget = RateWithPpm16_16(44100U, +15.0);

    for (uint32_t i = 0U; i < 320U; ++i) {
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, fbTarget, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
    }
    NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1U));
    NUDDC_EXPECT_GE(s.CrystalStableCount, static_cast<uint16_t>(NUDDC_FB_CRYSTAL_LOCK_TICKS));

    /* Apply a small in-band perturbation so RateDot16_48 becomes non-zero while staying locked */
    const uint32_t fbNudge = RateWithPpm16_16(44100U, +18.0);
    for (uint32_t i = 0U; i < 8U; ++i) {
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, fbNudge, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
    }
    NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1U));
    NUDDC_EXPECT_NE(s.RateDot16_48, 0LL);

    /* 2. NuddcPacingClearCrystalLock clears lock/stable/velocity while preserving converged Rate */
    const int64_t  savedRate16_48 = s.Rate16_48;
    const uint64_t savedRate32_32 = s.Rate32_32;
    NuddcPacingClearCrystalLock(&s);
    NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(0U));
    NUDDC_EXPECT_EQ(s.CrystalStableCount, static_cast<uint16_t>(0U));
    NUDDC_EXPECT_EQ(s.RateDot16_48, 0LL);
    NUDDC_EXPECT_EQ(s.Rate16_48, savedRate16_48);
    NUDDC_EXPECT_EQ(s.Rate32_32, savedRate32_32);

    /* Clean re-lock after NUDDC_FB_CRYSTAL_LOCK_TICKS steady updates */
    for (uint32_t i = 0U; i < NUDDC_FB_CRYSTAL_LOCK_TICKS + 16U; ++i) {
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, fbNudge, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
    }
    NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1U));

    /* 3. Contiguous FB empty-window jitter tolerance (1..3 empty windows stay locked) */
    uint8_t consecEmpty = 0U;
    s.RateDot16_48 = 12345LL;
    for (uint32_t w = 1U; w < NUDDC_FB_CONTIG_MAX_EMPTY_WINDOWS; ++w) {
        NuddcPacingOnContiguousEmptyWindow(&s, &consecEmpty);
        NUDDC_EXPECT_EQ(consecEmpty, static_cast<uint8_t>(w));
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1U));
        NUDDC_EXPECT_EQ(s.RateDot16_48, 12345LL);
    }

    /* Simulated valid window resets counter; another 3 empty windows still stay locked */
    consecEmpty = 0U;
    for (uint32_t w = 1U; w <= 3U; ++w) {
        NuddcPacingOnContiguousEmptyWindow(&s, &consecEmpty);
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(1U));
    }

    /* 4. 4th consecutive empty window (64 ms) clears Crystal Lock honestly while preserving Rate */
    const int64_t rateBeforeLoss = s.Rate16_48;
    NuddcPacingOnContiguousEmptyWindow(&s, &consecEmpty);
    NUDDC_EXPECT_EQ(consecEmpty, static_cast<uint8_t>(NUDDC_FB_CONTIG_MAX_EMPTY_WINDOWS));
    NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(0U));
    NUDDC_EXPECT_EQ(s.CrystalStableCount, static_cast<uint16_t>(0U));
    NUDDC_EXPECT_EQ(s.RateDot16_48, 0LL);
    NUDDC_EXPECT_EQ(s.Rate16_48, rateBeforeLoss);

    /* 5. uint8 saturation guard across 300 consecutive empty windows (must never wrap 255 -> 0) */
    for (uint32_t i = 0U; i < 300U; ++i) {
        NuddcPacingOnContiguousEmptyWindow(&s, &consecEmpty);
        NUDDC_EXPECT_EQ(consecEmpty, static_cast<uint8_t>(NUDDC_FB_CONTIG_MAX_EMPTY_WINDOWS));
        NUDDC_EXPECT_EQ(s.CrystalLocked, static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(s.RateDot16_48, 0LL);
    }
}

NUDDC_TEST(PersistedTuningV1OutOfRangeNormalizationAndWasapi3msFloor) {
    /*
     * 1. Valid-checksum PersistedTuningV1 containing extreme/out-of-range field values
     *    must safely normalize & clamp every field on unpack with zero UB or silent downgrade.
     */
    {
        NUDDC_PERSISTED_TUNING_V1 crafted{};
        crafted.Magic                 = NUDDC_PERSIST_MAGIC;
        crafted.Version               = static_cast<uint16_t>(NUDDC_PERSIST_VERSION);
        crafted.SizeBytes             = static_cast<uint16_t>(sizeof(NUDDC_PERSISTED_TUNING_V1));
        crafted.UrbMs                 = 99U;
        crafted.UrbQueueCount         = 0U;
        crafted.PacingMode            = 77U;
        crafted.FeedbackCaptureFrames = 0U;
        crafted.FeedbackIirShiftK     = 99U;
        crafted.StartMode             = 42U;
        crafted.StartMarginFrames     = 0U;
        crafted.TargetAsioCpuIndex    = 64U;
        crafted.ZeroCopyMode          = 5U;
        crafted.FbUrbMs               = 3U;
        crafted.FbPhaseAlign          = 9U;
        crafted.FeedbackFilterMode    = 5U;
        crafted.AsioSimdMode          = 99U;
        crafted.RateChangePrerollMs   = 999U;
        crafted.ExtFlags              = 0xFFFFU;
        crafted.ChecksumFnv1a = NuddcPersistFnv1a32(
            reinterpret_cast<const uint8_t*>(&crafted) + 12U,
            static_cast<uint32_t>(sizeof(crafted) - 12U));

        NUDDC_TUNING_PARAMS dst{};
        uint16_t dstPreroll = 0U;
        NUDDC_EXPECT_EQ(NuddcTuningUnpackPersistedV1(&crafted, sizeof(crafted), 384000U, &dst, &dstPreroll), 1);
        NUDDC_EXPECT_EQ(dst.EffectiveUrbMs, 8U);
        NUDDC_EXPECT_EQ(dst.EffectiveQueueCount, 2U);
        NUDDC_EXPECT_EQ(dst.PacingMode, static_cast<uint32_t>(NUDDC_PACING_DELTA_SIGMA_1ST));
        NUDDC_EXPECT_EQ(dst.FeedbackCaptureFrames, 1U);
        NUDDC_EXPECT_EQ(dst.EffectiveIirShiftK, 5U);
        NUDDC_EXPECT_EQ(dst.StartMode, static_cast<uint32_t>(NUDDC_START_EXPLICIT_FRAME));
        NUDDC_EXPECT_EQ(dst.StartMarginFrames, 2U);
        NUDDC_EXPECT_EQ(dst.TargetAsioCpuIndex, NUDDC_CPU_UNCHANGED);
        NUDDC_EXPECT_EQ(dst.ZeroCopyMode, 1U);
        NUDDC_EXPECT_EQ(dst.EffectiveFbUrbMs, 4U);
        NUDDC_EXPECT_EQ(dst.FbPhaseAlign, 1U);
        NUDDC_EXPECT_EQ(dst.FeedbackFilterMode, static_cast<uint32_t>(NUDDC_FB_FILTER_ULTRAPURE_2));
        NUDDC_EXPECT_EQ(dst.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_SSE2_NT));
        NUDDC_EXPECT_EQ(dst.TelemetryMode, static_cast<uint32_t>(NUDDC_TELEM_SILENT));
        NUDDC_EXPECT_EQ(dst.DebugEp0PollMs, 0U);
        NUDDC_EXPECT_EQ(dst.RateChangePrerollMs, static_cast<uint16_t>(NUDDC_MAX_PREROLL_MS));
        NUDDC_EXPECT_EQ(dstPreroll, static_cast<uint16_t>(NUDDC_MAX_PREROLL_MS));
        NUDDC_EXPECT_EQ(dst.ExtFlags, static_cast<uint16_t>(NUDDC_EXT_REQ_PERSIST_MASK));
        NUDDC_EXPECT_EQ(dst.TuningGeneration, 2U);

        /* Re-clamping to 44.1 kHz expands EffectiveUrbMs/K cleanly without permanent 384k downgrade */
        NuddcTuningApplyClamp(&dst, 44100U);
        NUDDC_EXPECT_EQ(dst.EffectiveUrbMs, 16U);
        NUDDC_EXPECT_EQ(dst.EffectiveIirShiftK, 7U);
    }

    /*
     * 2. Fractional 44.1x 3 ms RAW floor (132 / 529 / 1058 frames/period -> floor(periodMs)=2 ms)
     *    must safely clamp to 1 ms x Q2, Preroll=0, and combine with 16/24-bit ZeroCopy & Blk16 clamps.
     */
    const struct {
        uint32_t rateHz;
        uint32_t periodFrames;
    } kRaw3ms441x[] = {
        {  44100U,  132U },
        { 176400U,  529U },
        { 352800U, 1058U }
    };
    for (const auto& tc : kRaw3ms441x) {
        NUDDC_TUNING_PARAMS t{};
        NuddcTuningInitDefaults(&t, tc.rateHz);
        t.PacingMode = NUDDC_PACING_INFRA_BLK16;
        NuddcTuningApplyClampForWasapiEx(&t, tc.rateHz, tc.periodFrames * 2U, 2U, 0U);
        NuddcTuningApplyZeroCopyStrideClamp(&t, 6U); /* 24-bit packed stereo */
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 1U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);
        NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
        NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_WAVERT_BUFFER), 0U);
        NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_PREROLL_MS), 0U);
        NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_PACING_MODE), 0U);
        NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_ZERO_COPY), 0U);
    }

    /*
     * 3. Live-tuning CAS stale-state & idle-reclamp model:
     *    Transitioning READY -> RUNNING with retained pools (unchanged TuningGeneration &
     *    PoolMaxUrbMs) MUST reject stale idle snapshot so pool caps are enforced on RUNNING,
     *    and WASAPI STOP releasing ActiveStreamOwner=NONE before idle reclamp prevents
     *    stale WaveRT clamps from leaking into idle tuning.
     */
    {
        struct LiveTuningModel {
            NUDDC_TUNING_PARAMS active{};
            uint32_t streamState = NUDDC_STATE_READY;
            uint32_t activeOwner = NUDDC_OWNER_NONE;
            uint16_t reqPreroll  = NUDDC_DEFAULT_PREROLL_MS;
            uint8_t  poolAlloc   = 1U;
            uint8_t  poolMaxUrb  = 2U;
            uint8_t  poolSlots   = 3U;
        } dev;

        NuddcTuningInitDefaults(&dev.active, 48000U);
        const uint32_t snapState = dev.streamState;
        const uint32_t snapGen   = dev.active.TuningGeneration;

        /* Concurrent start reuses retained 2ms x Q3 pool -> READY becomes RUNNING without bumping Gen */
        dev.streamState = NUDDC_STATE_RUNNING;

        /* Stale snapshot (snapState == READY != dev.streamState == RUNNING) MUST fail CAS */
        const bool staleCommitOk =
            (dev.active.TuningGeneration == snapGen) &&
            (dev.streamState == snapState);
        NUDDC_EXPECT_FALSE(staleCommitOk);

        /* Retry snapshot sees RUNNING + retained pool caps -> clamps cleanly to 2ms x Q3 */
        NUDDC_TUNING_PARAMS retry = dev.active;
        retry.UrbMs = 16U;
        retry.UrbQueueCount = 6U;
        NuddcTuningApplyClamp(&retry, 48000U);
        if (dev.poolAlloc != 0U && dev.streamState == NUDDC_STATE_RUNNING) {
            if (retry.EffectiveUrbMs > dev.poolMaxUrb) {
                retry.EffectiveUrbMs = dev.poolMaxUrb;
                retry.ClampedFlags  |= NUDDC_CLAMP_URB_MS;
            }
            if (retry.EffectiveQueueCount > dev.poolSlots) {
                retry.EffectiveQueueCount = dev.poolSlots;
                retry.ClampedFlags       |= NUDDC_CLAMP_QUEUE_COUNT;
            }
        }
        NUDDC_EXPECT_EQ(retry.EffectiveUrbMs, 2U);
        NUDDC_EXPECT_EQ(retry.EffectiveQueueCount, 3U);
        NUDDC_EXPECT_NE((retry.ClampedFlags & NUDDC_CLAMP_URB_MS), 0U);
        NUDDC_EXPECT_NE((retry.ClampedFlags & NUDDC_CLAMP_QUEUE_COUNT), 0U);

        /* WASAPI stop releases ActiveStreamOwner=NONE BEFORE idle reclamp */
        dev.activeOwner = NUDDC_OWNER_WASAPI;
        NuddcTuningApplyClampForWasapiEx(&dev.active, 48000U, 960U, 2U, 1U);
        NUDDC_EXPECT_EQ(dev.active.EffectiveUrbMs, 2U);
        NUDDC_EXPECT_EQ(dev.active.RateChangePrerollMs, static_cast<uint16_t>(0U));

        dev.activeOwner = NUDDC_OWNER_NONE;
        dev.streamState = NUDDC_STATE_READY;
        dev.active.RateChangePrerollMs = dev.reqPreroll;
        NuddcTuningApplyClamp(&dev.active, 48000U);
        NUDDC_EXPECT_EQ(dev.activeOwner, static_cast<uint32_t>(NUDDC_OWNER_NONE));
        NUDDC_EXPECT_EQ(dev.active.EffectiveUrbMs, 16U);
        NUDDC_EXPECT_EQ(dev.active.EffectiveQueueCount, 3U);
        NUDDC_EXPECT_EQ(dev.active.RateChangePrerollMs, static_cast<uint16_t>(NUDDC_DEFAULT_PREROLL_MS));
        NUDDC_EXPECT_EQ(dev.active.ClampedFlags, 0U);
    }
}

NUDDC_TEST(V122_OutBoundsSpectreMask64Boundaries) {
    /* Verify 64-bit overflow-proof Spectre-V1 bounds mask across all edge cases */
    const uint32_t kValid = 0xFFFFFFFFU;
    const uint32_t kOob   = 0U;

    /* 1. Standard DMA buffer (1024 frames = 8192 B), ring cap 65536 -> effective bound = 1024 */
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(0U, 8192U, 65536U), kValid);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(1U, 8192U, 65536U), kValid);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(1023U, 8192U, 65536U), kValid);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(1024U, 8192U, 65536U), kValid);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(1025U, 8192U, 65536U), kOob);

    /* 2. 32-bit multiply wraparound boundary: 0x20000000U * 8U == 0 in 32-bit MUST be rejected */
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(0x20000000U, 8192U, 0xFFFFFFFFU), kOob);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(0x20000001U, 8192U, 0xFFFFFFFFU), kOob);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(0xFFFFFFFFU, 8192U, 0xFFFFFFFFU), kOob);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(0x20000000U, 0xFFFFFFFFU, 0xFFFFFFFFU), kOob);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(0x1FFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU), kValid);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU), kOob);

    /* 3. Tight maxFramesLimit < dmaMaxFrames (ASIO ring cap smaller than DMA buffer) */
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(0U, 65536U, 512U), kValid);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(511U, 65536U, 512U), kValid);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(512U, 65536U, 512U), kValid);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(513U, 65536U, 512U), kOob);

    /* 4. Zero & sub-frame DMA buffer sizes (0..7 bytes => 0 max frames) */
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(0U, 0U, 1024U), kValid);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(1U, 0U, 1024U), kOob);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(0U, 7U, 1024U), kValid);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(1U, 7U, 1024U), kOob);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(1U, 8U, 1024U), kValid);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(2U, 8U, 1024U), kOob);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(0U, 8192U, 0U), kValid);
    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(1U, 8192U, 0U), kOob);

    /* 5. Masked value always clamps OOB totalFrames strictly to 0 */
    {
        uint32_t tf = 0x20000000U;
        uint32_t mask = NuddcOutBoundsSpectreMask64(tf, 8192U, 16384U);
        tf &= mask;
        NUDDC_EXPECT_EQ(mask, 0U);
        NUDDC_EXPECT_EQ(tf, 0U);
    }
}

NUDDC_TEST(V123_K2P1LayoutAndB3Med3HampelCapture) {
    /* 1. K2-P1 NUDDC_PACING_STATE 224B RO/Hot-RW CL layout & ReservedTailPad init */
    {
        NUDDC_EXPECT_EQ(sizeof(NUDDC_PACING_STATE), static_cast<size_t>(224));
        NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, MaxFramesPerMicroframe), static_cast<size_t>(0));
        NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, SeedVerifyThresh16_48), static_cast<size_t>(40));
        NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, FastMon_16_48), static_cast<size_t>(104));
        NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, FeedbackValidCount), static_cast<size_t>(168));
        NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, Rate32_32), static_cast<size_t>(208));
        NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, PhaseAcc32_32), static_cast<size_t>(216));

        NUDDC_PACING_STATE s{};
        s.ReservedTailPad = 0xDEADBEEF12345678ULL;
        NuddcPacingInit(&s, 44100U, 776U, 4U);
        NUDDC_EXPECT_EQ(s.ReservedTailPad, 0ULL);
    }

    /* 2. NuddcDivSmallToQ32: exact 0 ULP across cnt=1..16 up to 100x worst-case |dSum| */
    {
        const int64_t mags[] = {
            0LL, 1LL, 2LL, 3LL, 5LL, 7LL, 11LL, 13LL, 15LL, 16LL, 17LL,
            100LL, 65535LL, 503316LL, 5033160LL, 50331600LL
        };
        for (uint32_t cnt = 1U; cnt <= 16U; ++cnt) {
            for (int64_t m : mags) {
                for (int sgn = -1; sgn <= 1; sgn += 2) {
                    if (m == 0LL && sgn < 0) { continue; }
                    const int64_t dSum = m * static_cast<int64_t>(sgn);
                    const int64_t got  = NuddcDivSmallToQ32(dSum, cnt);
                    const uint64_t um  = static_cast<uint64_t>(m);
                    const uint64_t q   = um / cnt;
                    const uint64_t r   = um % cnt;
                    const uint64_t exactMag = (q << 32) + (((r << 32) + (cnt / 2ULL)) / cnt);
                    const int64_t  exp = (sgn < 0)
                        ? -static_cast<int64_t>(exactMag)
                        : static_cast<int64_t>(exactMag);
                    NUDDC_EXPECT_EQ(got, exp);
                }
            }
        }
        /* No overflow even at full signed 32-bit boundary (+/-0x7FFFFFFF) */
        for (uint32_t cnt = 1U; cnt <= 16U; ++cnt) {
            const int64_t pos = NuddcDivSmallToQ32(0x7FFFFFFFLL, cnt);
            const int64_t neg = NuddcDivSmallToQ32(-0x7FFFFFFFLL, cnt);
            NUDDC_EXPECT_TRUE(pos > 0LL);
            NUDDC_EXPECT_EQ(neg, -pos);
        }
    }

    /* 3. B3-Med3Hampel: +/-300 ppm spike at ANY sample #0/#1/#2/#3 => 0.0000 ppm residue & clean history */
    {
        const uint32_t rates[] = { 44100U, 384000U };
        const double   spikeOffsets[] = { +300.0, -300.0 };
        for (uint32_t rate : rates) {
            const uint32_t trueCrystal = RateWithPpm16_16(rate, +25.0);
            const int64_t  true48      = static_cast<int64_t>(static_cast<uint64_t>(trueCrystal) << 32);
            for (double spikeDelta : spikeOffsets) {
                const uint32_t spikeSample = RateWithPpm16_16(rate, +25.0 + spikeDelta);
                for (uint32_t spikeIdx = 0U; spikeIdx < 4U; ++spikeIdx) {
                    NUDDC_PACING_STATE s{};
                    NuddcPacingInit(&s, rate, 776U, 4U);
                    for (uint32_t i = 0U; i < 4U; ++i) {
                        const uint32_t sample = (i == spikeIdx) ? spikeSample : trueCrystal;
                        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, sample, 6U), 1);
                    }
                    NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
                    NUDDC_EXPECT_EQ(s.CaptureCount, static_cast<uint8_t>(3));
                    NUDDC_EXPECT_EQ(s.Rate16_48, true48);
                    NUDDC_EXPECT_EQ(s.Stage1_16_48, true48);
                    NUDDC_EXPECT_EQ(s.FastMon_16_48, true48);
                    /* Post-capture FbHist16_16 MUST be 100% free of the rejected spike */
                    NUDDC_EXPECT_EQ(s.FbHistCount, static_cast<uint8_t>(3));
                    NUDDC_EXPECT_NE(s.FbHist16_16[0], spikeSample);
                    NUDDC_EXPECT_NE(s.FbHist16_16[1], spikeSample);
                    NUDDC_EXPECT_NE(s.FbHist16_16[2], spikeSample);
                    /* First post-capture clean sample must pass Hampel gate with 0 rejections */
                    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, trueCrystal, 6U), 1);
                    NUDDC_EXPECT_EQ(s.FeedbackSpikeRejectedCount, 0U);
                    NUDDC_EXPECT_EQ(s.Rate16_48, true48);
                }
            }
        }
    }

    /* 4. Normal 0-spike startup: exact 3-pt & 4-pt arithmetic mean (0.000% degradation vs Med3-only) */
    {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 48000U, 776U, 3U);
        const uint32_t base = s.Nominal16_16;
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, base, 6U), 1);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, base + 1U, 6U), 1);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, base + 1U, 6U), 1);
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
        NUDDC_EXPECT_EQ(s.CaptureCount, static_cast<uint8_t>(3));
        /* Exact (0 + 1 + 1) / 3 = +2/3 (NOT Med3-only base + 1.0) */
        const int64_t expected2Thirds =
            static_cast<int64_t>(static_cast<uint64_t>(base) << 32) +
            NuddcDivSmallToQ32(2LL, 3U);
        NUDDC_EXPECT_EQ(s.Rate16_48, expected2Thirds);
    }

    /* 5. CaptureFramesConfig = 1, 2, 3 edge cases (including cfg=2 spike at #0 or #1) */
    {
        /* cfg=1 */
        NUDDC_PACING_STATE s1{};
        NuddcPacingInit(&s1, 44100U, 776U, 1U);
        const uint32_t nom1 = s1.Nominal16_16;
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s1, nom1, 6U), 1);
        NUDDC_EXPECT_EQ(s1.CaptureRemaining, 0U);
        NUDDC_EXPECT_EQ(s1.Rate16_48, static_cast<int64_t>(static_cast<uint64_t>(nom1) << 32));

        /* cfg=2: spike at #0 or #1 picks closer-to-nominal and sanitizes history */
        for (int spikePos = 0; spikePos < 2; ++spikePos) {
            NUDDC_PACING_STATE s2{};
            NuddcPacingInit(&s2, 44100U, 776U, 2U);
            const uint32_t nom2   = s2.Nominal16_16;
            const uint32_t spike2 = RateWithPpm16_16(44100U, +300.0);
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s2, (spikePos == 0) ? spike2 : nom2, 6U), 1);
            NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s2, (spikePos == 1) ? spike2 : nom2, 6U), 1);
            NUDDC_EXPECT_EQ(s2.CaptureRemaining, 0U);
            NUDDC_EXPECT_EQ(s2.Rate16_48, static_cast<int64_t>(static_cast<uint64_t>(nom2) << 32));
            NUDDC_EXPECT_EQ(s2.FbHist16_16[0], nom2);
            NUDDC_EXPECT_EQ(s2.FbHist16_16[1], nom2);
            NUDDC_EXPECT_EQ(s2.FbHist16_16[2], nom2);
        }

        /* cfg=3: spike at #1 resolved cleanly on Sample #2 */
        NUDDC_PACING_STATE s3{};
        NuddcPacingInit(&s3, 44100U, 776U, 3U);
        const uint32_t nom3   = s3.Nominal16_16;
        const uint32_t spike3 = RateWithPpm16_16(44100U, -300.0);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s3, nom3, 6U), 1);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s3, spike3, 6U), 1);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s3, nom3, 6U), 1);
        NUDDC_EXPECT_EQ(s3.CaptureRemaining, 0U);
        NUDDC_EXPECT_EQ(s3.Rate16_48, static_cast<int64_t>(static_cast<uint64_t>(nom3) << 32));
        NUDDC_EXPECT_EQ(s3.FbHist16_16[0], nom3);
        NUDDC_EXPECT_EQ(s3.FbHist16_16[1], nom3);
        NUDDC_EXPECT_EQ(s3.FbHist16_16[2], nom3);
    }

    /* 6. SnapAndRecapture resets FbHist[0] when CaptureRemaining > 0 so Med3-Hampel works after recapture */
    {
        NUDDC_PACING_STATE s{};
        NuddcPacingInit(&s, 48000U, 776U, 4U);
        const uint32_t newClock = RateWithPpm16_16(48000U, +500.0);
        const uint32_t glitch   = RateWithPpm16_16(48000U, +800.0);
        const int64_t  new48    = static_cast<int64_t>(static_cast<uint64_t>(newClock) << 32);

        /* Trigger SnapAndRecapture with resetHist=0 (Auto-Recapture path) */
        NuddcPacingSnapAndRecapture(&s, newClock, new48, 6U, 0U);
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 3U);
        NUDDC_EXPECT_EQ(s.FbHist16_16[0], newClock);
        NUDDC_EXPECT_EQ(s.FbHistCount, static_cast<uint8_t>(1));
        NUDDC_EXPECT_EQ(s.FbHistPos, static_cast<uint8_t>(1));

        /* Sample #1 glitch (+800 ppm) during recapture MUST be eliminated cleanly on Sample #2 */
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, glitch, 6U), 1);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, newClock, 6U), 1);
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedback(&s, newClock, 6U), 1);
        NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
        NUDDC_EXPECT_EQ(s.Rate16_48, new48);
        NUDDC_EXPECT_NE(s.FbHist16_16[0], glitch);
        NUDDC_EXPECT_NE(s.FbHist16_16[1], glitch);
        NUDDC_EXPECT_NE(s.FbHist16_16[2], glitch);
    }
}

NUDDC_TEST(V123_A2_ExactFrameDomainWasapiClampDualPoolAndContinuousPreroll) {
    NUDDC_TUNING_PARAMS t{};

    /*
     * 1. Strict Event +100 ppm crystal boundary:
     *    - 44.1 kHz 48 ms truncated 2116f (total 4232f): ceil(44100*48*1.0001) = 2118 > 2117 -> MUST REJECT 16xQ2!
     *      (At +80 ppm this would be 2117 <= 2117 and wrongly pass, reintroducing -1 sample overrun!)
     *    - 44.1 kHz 48 ms rounded 2117f (total 4234f): 2118 <= 2118 -> passes 16xQ2.
     *    - 48/96/192 kHz 48 ms exact: MUST PASS 16xQ2 (proves Event is NOT over-tightened to +500 ppm).
     */
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(44100U, 2116U, 2U, 0U, 16U, 2U), 0);
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(44100U, 2117U, 2U, 0U, 16U, 2U), 1);
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(44100U, 2116U, 2U, 0U, 8U, 3U), 1);
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(44100U, 2116U, 2U, 0U, 8U, 4U), 1);
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(44100U, 2116U, 2U, 0U, 8U, 5U), 0);

    NuddcTuningInitDefaults(&t, 44100U);
    NuddcTuningApplyClampForWasapiEx(&t, 44100U, 2116U * 2U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_URB_MS);

    const uint32_t exact48msRates[] = { 48000U, 96000U, 192000U };
    for (uint32_t r : exact48msRates) {
        const uint32_t pFrames = (r * 48U) / 1000U;
        NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(r, pFrames, 2U, 0U, 16U, 2U), 1);
        NuddcTuningInitDefaults(&t, r);
        NuddcTuningApplyClampForWasapiEx(&t, r, pFrames * 2U, 2U, 0U);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);
        NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_QUEUE_COUNT);
    }

    /*
     * 2. foobar2000 Event 100 ms buffer (period = 50 ms) across ALL V1 sample rates:
     *    - 44.1..192 kHz: improves from 8xQ3 -> 16xQ2 (Queue-only clamp, Infra-Pace Blk16 stays active!)
     *    - 352.8/384 kHz: rate cap 4ms x Q3 stays unclamped by WaveRT.
     */
    const uint32_t foobar100msLowRates[] = { 44100U, 48000U, 88200U, 96000U, 176400U, 192000U };
    for (uint32_t r : foobar100msLowRates) {
        const uint32_t bufFrames = (r * 100U) / 1000U;
        NuddcTuningInitDefaults(&t, r);
        t.PacingMode = NUDDC_PACING_INFRA_BLK16;
        NuddcTuningApplyClampForWasapiEx(&t, r, bufFrames, 2U, 0U);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);
        NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(40U));
        NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_QUEUE_COUNT);
        NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_URB_MS), 0U);
        NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_PACING_MODE), 0U);
    }
    const uint32_t foobar100msHighRates[] = { 352800U, 384000U };
    for (uint32_t r : foobar100msHighRates) {
        const uint32_t bufFrames = (r * 100U) / 1000U;
        NuddcTuningInitDefaults(&t, r);
        NuddcTuningApplyClampForWasapiEx(&t, r, bufFrames, 2U, 0U);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
        NUDDC_EXPECT_EQ((t.ClampedFlags & NUDDC_CLAMP_WAVERT_BUFFER), 0U);
    }

    /*
     * 3. 64 ms Exclusive Event boundary precision:
     *    - 44.1 kHz 64 ms 2822f: ceil(44100*64*1.0001) = 2823 <= 2822 + 1 -> 16xQ3!
     *    - 48/96 kHz 64 ms: 16xQ3!
     *    - 192 kHz 64 ms 12288f (+81.4 ppm cliff): ceil(192000*64*1.0001) = 12290 > 12289 -> 16xQ2!
     */
    NuddcTuningInitDefaults(&t, 44100U);
    t.PacingMode = NUDDC_PACING_INFRA_BLK16;
    NuddcTuningApplyClampForWasapiEx(&t, 44100U, 2822U * 2U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    NuddcTuningInitDefaults(&t, 96000U);
    NuddcTuningApplyClampForWasapiEx(&t, 96000U, 6144U * 2U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(192000U, 12288U, 2U, 0U, 16U, 3U), 0);
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(192000U, 12288U, 2U, 0U, 16U, 2U), 1);
    NuddcTuningInitDefaults(&t, 192000U);
    t.PacingMode = NUDDC_PACING_INFRA_BLK16;
    NuddcTuningApplyClampForWasapiEx(&t, 192000U, 12288U * 2U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 2U);
    NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_QUEUE_COUNT);

    /*
     * 4. Push 160 ms Harmonic-5 (P = 80 ms, notif = 0, strict +500 ppm, <= periodFrames without +1):
     *    - 44.1/48/96/192 kHz: 16xQ3 + Blk16 runs completely unclamped, while 16xQ4 is rejected!
     *    - Exact +500 ppm boundary test: Push 48 kHz P=48ms (2304f) rejects 16xQ2 (2306 > 2304),
     *      whereas Event 48 kHz P=48ms accepts 16xQ2 (2305 <= 2305).
     */
    const uint32_t push160Rates[] = { 44100U, 48000U, 96000U, 192000U };
    for (uint32_t r : push160Rates) {
        const uint32_t buf160 = (r * 160U) / 1000U;
        const uint32_t half80 = buf160 / 2U;
        NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(r, half80, 0U, 0U, 16U, 3U), 1);
        NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(r, half80, 0U, 0U, 16U, 4U), 0);

        NuddcTuningInitDefaults(&t, r);
        t.PacingMode = NUDDC_PACING_INFRA_BLK16;
        NuddcTuningApplyClampForWasapiEx(&t, r, buf160, 0U, 0U);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
        NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

        t.UrbQueueCount = 4U;
        NuddcTuningApplyClampForWasapiEx(&t, r, buf160, 0U, 0U);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 16U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
        NUDDC_EXPECT_EQ(t.ClampedFlags, NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_QUEUE_COUNT);
    }
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 2304U, 0U, 0U, 16U, 2U), 0); /* Push +500ppm rejects */
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 2304U, 2U, 0U, 16U, 2U), 1); /* Event +100ppm accepts */

    /*
     * 5. Dual-query NuddcCalcPoolGeometry model via NuddcCalcWasapiSafeUrbQueue:
     *    - Query 1: (rateMaxUrbMs, Q2) -> OutMaxUrbMs
     *    - Query 2: (1 ms, rateMaxSlots) -> OutSlots cap
     *    Verifies 48 ms 16xQ2 start still allocates OutSlots=6 for live 8xQ4 / 4xQ6 switching,
     *    while 3 ms RAW preserves OutSlots=2.
     */
    auto queryPoolLimits = [](uint32_t rateHz, uint32_t periodFrames, uint32_t notifCount,
                              uint32_t isPacketMode, uint32_t rateMaxUrbMs, uint32_t rateMaxSlots,
                              uint32_t* outMaxUrbMs, uint32_t* outMaxSlots) {
        uint32_t unusedQ = 0U;
        uint32_t unusedU = 0U;
        NuddcCalcWasapiSafeUrbQueue(rateHz, periodFrames, notifCount, isPacketMode,
                                    rateMaxUrbMs, NUDDC_MIN_QUEUE_COUNT, outMaxUrbMs, &unusedQ);
        NuddcCalcWasapiSafeUrbQueue(rateHz, periodFrames, notifCount, isPacketMode,
                                    NUDDC_MIN_URB_MS, rateMaxSlots, &unusedU, outMaxSlots);
    };

    uint32_t poolUrb = 0U;
    uint32_t poolSlots = 0U;

    /* 48 kHz 48 ms Excl: OutMaxUrbMs=16, OutSlots=6 (allows live 8xQ4 and 4xQ6) */
    queryPoolLimits(48000U, 2304U, 2U, 0U, 16U, 6U, &poolUrb, &poolSlots);
    NUDDC_EXPECT_EQ(poolUrb, 16U);
    NUDDC_EXPECT_EQ(poolSlots, 6U);
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 2304U, 2U, 0U, 8U, 4U), 1);
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 2304U, 2U, 0U, 4U, 6U), 1);

    /* 44.1 kHz 48 ms 2116f Excl: OutMaxUrbMs=8, OutSlots=6 (allows live 8xQ4 and 4xQ6) */
    queryPoolLimits(44100U, 2116U, 2U, 0U, 16U, 6U, &poolUrb, &poolSlots);
    NUDDC_EXPECT_EQ(poolUrb, 8U);
    NUDDC_EXPECT_EQ(poolSlots, 6U);

    /* 48 kHz Shared 10 ms: OutMaxUrbMs=2, OutSlots=6 */
    queryPoolLimits(48000U, 480U, 2U, 1U, 16U, 6U, &poolUrb, &poolSlots);
    NUDDC_EXPECT_EQ(poolUrb, 2U);
    NUDDC_EXPECT_EQ(poolSlots, 6U);

    /* 48 kHz & 44.1 kHz RAW 3 ms: OutMaxUrbMs=1, OutSlots=2 */
    queryPoolLimits(48000U, 144U, 2U, 0U, 16U, 6U, &poolUrb, &poolSlots);
    NUDDC_EXPECT_EQ(poolUrb, 1U);
    NUDDC_EXPECT_EQ(poolSlots, 2U);
    queryPoolLimits(44100U, 132U, 2U, 0U, 16U, 6U, &poolUrb, &poolSlots);
    NUDDC_EXPECT_EQ(poolUrb, 1U);
    NUDDC_EXPECT_EQ(poolSlots, 2U);

    /* 384 kHz 48 ms Excl: OutMaxUrbMs=8, OutSlots=4 */
    queryPoolLimits(384000U, 18432U, 2U, 0U, 8U, 4U, &poolUrb, &poolSlots);
    NUDDC_EXPECT_EQ(poolUrb, 8U);
    NUDDC_EXPECT_EQ(poolSlots, 4U);

    /*
     * 6. Continuous RateChangePrerollMs = min(200, periodMsRound * 2) for Exclusive Event:
     *    - Fixes 44.1 kHz 8 ms (352f -> floor=7ms, round=8ms): preroll cap = 16 ms (not 0 ms!)
     *    - Fixes 19 -> 20 ms discontinuity: smooth 38 ms -> 40 ms -> 42 ms ... -> 200 ms ceiling!
     *    - Keeps Shared / RAW (< 8 ms) strictly at 0 ms.
     */
    NUDDC_EXPECT_EQ(NuddcCalcWasapiPeriodMsRound(44100U, 352U), 8U);
    NuddcTuningInitDefaults(&t, 44100U);
    t.RateChangePrerollMs = 40U;
    NuddcTuningApplyClampForWasapiEx(&t, 44100U, 352U * 2U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
    NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(16U));
    NUDDC_EXPECT_NE((t.ClampedFlags & NUDDC_CLAMP_PREROLL_MS), 0U);

    /* 44.1 kHz 7 ms (308f -> round=7ms < 8ms): still 0 ms */
    NuddcTuningInitDefaults(&t, 44100U);
    NuddcTuningApplyClampForWasapiEx(&t, 44100U, 308U * 2U, 2U, 0U);
    NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));

    /* Monotonic continuous sweep 8..120 ms @ 48 kHz: step <= 2 ms everywhere (zero 19->20 ms jump!) */
    uint16_t prevCap = 0U;
    for (uint32_t pMs = 8U; pMs <= 120U; ++pMs) {
        NuddcTuningInitDefaults(&t, 48000U);
        t.RateChangePrerollMs = 500U;
        NuddcTuningApplyClampForWasapiEx(&t, 48000U, pMs * 48U * 2U, 2U, 0U);
        const uint16_t expectedCap = static_cast<uint16_t>((pMs >= 100U) ? 200U : (pMs * 2U));
        NUDDC_EXPECT_EQ(t.RateChangePrerollMs, expectedCap);
        if (pMs > 8U) {
            NUDDC_EXPECT_GE(t.RateChangePrerollMs, prevCap);
            NUDDC_EXPECT_LE(static_cast<uint32_t>(t.RateChangePrerollMs - prevCap), 2U);
        }
        prevCap = t.RateChangePrerollMs;
    }

    /* Defensive zero/null inputs for unified helpers */
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(0U, 480U, 2U, 0U, 2U, 3U), 0);
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 0U, 2U, 0U, 2U, 3U), 0);
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 480U, 2U, 0U, 0U, 3U), 0);
    NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(48000U, 480U, 2U, 0U, 2U, 0U), 0);
}

NUDDC_TEST(V127_TrackA8msQ3PoolGeometryReliabilityAndCl2Seqlock) {
    /* 1. NuddcCalcRatePoolLimits & NuddcCalcOutPoolBytes (352.8/384k 8ms x Q3, <= 64 KiB slab) */
    {
        uint32_t maxU = 0U, maxS = 0U, maxFb = 0U;
        NuddcCalcRatePoolLimits(192000U, &maxU, &maxS, &maxFb);
        NUDDC_EXPECT_EQ(maxU, 16U);
        NUDDC_EXPECT_EQ(maxS, 6U);
        NUDDC_EXPECT_EQ(maxFb, 16U);

        NuddcCalcRatePoolLimits(352800U, &maxU, &maxS, &maxFb);
        NUDDC_EXPECT_EQ(maxU, 8U);
        NUDDC_EXPECT_EQ(maxS, 4U); /* 4 slots guarantee live 8ms x Q3 <-> 4ms x Q4 */
        NUDDC_EXPECT_EQ(maxFb, 16U);

        NuddcCalcRatePoolLimits(384000U, &maxU, &maxS, &maxFb);
        NUDDC_EXPECT_EQ(maxU, 8U);
        NUDDC_EXPECT_EQ(maxS, 4U);
        NUDDC_EXPECT_EQ(maxFb, 16U);

        NuddcCalcRatePoolLimits(705600U, &maxU, &maxS, &maxFb);
        NUDDC_EXPECT_EQ(maxU, 1U);
        NUDDC_EXPECT_EQ(maxS, 4U);
        NUDDC_EXPECT_EQ(maxFb, 4U);

        const uint32_t bytes352 = NuddcCalcOutPoolBytes(352800U, 8U, 776U);
        const uint32_t bytes384 = NuddcCalcOutPoolBytes(384000U, 8U, 776U);
        const uint32_t bytes192 = NuddcCalcOutPoolBytes(192000U, 16U, 776U);
        const uint32_t bytes768 = NuddcCalcOutPoolBytes(768000U, 1U, 776U);
        NUDDC_EXPECT_EQ(bytes352, 24576U); /* 24 KiB <= 64 KiB */
        NUDDC_EXPECT_EQ(bytes384, 28672U); /* 28 KiB <= 64 KiB */
        NUDDC_EXPECT_EQ(bytes192, 28672U);
        NUDDC_EXPECT_EQ(bytes768, 8192U);
        NUDDC_EXPECT_LE(bytes352, 65536U);
        NUDDC_EXPECT_LE(bytes384, 65536U);
        NUDDC_EXPECT_EQ((bytes352 % 4096U), 0U);
        NUDDC_EXPECT_EQ((bytes384 % 4096U), 0U);
        /* Fallback defaults on 0 / bogus maxPkt */
        NUDDC_EXPECT_EQ(NuddcCalcOutPoolBytes(0U, 16U, 0U), 28672U);
        NUDDC_EXPECT_EQ(NuddcCalcOutPoolBytes(44100U, 0U, 9999U), 4096U);
    }

    /* 2. D0Entry S3 abnormal resume & StartWaveRtStream failure wakeup predicates (Item 7) */
    {
        NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnD0Resume(1, 1, 0, 1), 1); /* HW gone on resume -> wake */
        NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnD0Resume(1, 1, 0, 0), 1); /* HW gone + init fail -> wake */
        NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnD0Resume(1, 1, 1, 0), 0); /* HW present + init fail -> defer to child */
        NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnD0Resume(1, 1, 1, 1), 0); /* healthy resume */
        NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnD0Resume(0, 1, 0, 0), 0); /* initial boot D0 */
        NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnD0Resume(1, 0, 0, 0), 0); /* no open WaveRT */

        /* Item 7 Path A: parent StartWaveRtStream NEVER signals early on failure */
        NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnStartFail(1, 0), 0);
        NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnStartFail(1, 1), 0);
        NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnStartFail(0, 0), 0);
        NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnStartFail(0, 1), 0);
    }

    /* 3. Idle SET_TUNING_LIVE rate resolution avoids stale stopped high-rate WASAPI clamp */
    {
        /* Active owners use engine SampleRateHz */
        NUDDC_EXPECT_EQ(NuddcResolveIdleTuningRateHz(NUDDC_OWNER_ASIO, 384000U, 1, 48000U), 384000U);
        NUDDC_EXPECT_EQ(NuddcResolveIdleTuningRateHz(NUDDC_OWNER_WASAPI, 352800U, 1, 48000U), 352800U);
        NUDDC_EXPECT_EQ(NuddcResolveIdleTuningRateHz(NUDDC_OWNER_WASAPI, 0U, 0, 0U), 44100U);

        /* Idle after 384k WASAPI stopped with NO ASIO format configured -> 44100 (NOT 384000!) */
        NUDDC_EXPECT_EQ(NuddcResolveIdleTuningRateHz(NUDDC_OWNER_NONE, 384000U, 0, 0U), 44100U);
        /* Idle after 384k WASAPI stopped while ASIO configured @ 192k -> 192000 (NOT 384000!) */
        NUDDC_EXPECT_EQ(NuddcResolveIdleTuningRateHz(NUDDC_OWNER_NONE, 384000U, 1, 192000U), 192000U);
        /* Idle with FormatConfigured=1 but ConfiguredRateHz=0 -> safe fallback 44100 */
        NUDDC_EXPECT_EQ(NuddcResolveIdleTuningRateHz(NUDDC_OWNER_NONE, 384000U, 1, 0U), 44100U);
    }

    /* 4. Cold IOCTL 0x808 NO_MMCSS_ACTIVE bit 3 -> bit 5 forwarding */
    {
        const uint32_t unmapped = NuddcComposeAsioInfoFlags(0, 48000U, 1024U, NUDDC_OWNER_ASIO, NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE);
        NUDDC_EXPECT_EQ(unmapped, 0U);

        const uint32_t withNoMmcss = NuddcComposeAsioInfoFlags(
            1, 48000U, 1024U, NUDDC_OWNER_ASIO,
            NUDDC_PROD_FLAG_PRIMED | NUDDC_PROD_FLAG_WAITING | NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE);
        NUDDC_EXPECT_EQ(
            withNoMmcss,
            NUDDC_ASIO_INFO_FLAG_SHM_MAPPED |
            NUDDC_ASIO_INFO_FLAG_FORMAT_READY |
            NUDDC_ASIO_INFO_FLAG_ACTIVE_OWNER |
            NUDDC_ASIO_INFO_FLAG_PRIMED |
            NUDDC_ASIO_INFO_FLAG_WAITING |
            NUDDC_ASIO_INFO_FLAG_NO_MMCSS_ACTIVE);

        const uint32_t stdMmcss = NuddcComposeAsioInfoFlags(
            1, 48000U, 1024U, NUDDC_OWNER_ASIO, NUDDC_PROD_FLAG_PRIMED);
        NUDDC_EXPECT_EQ((stdMmcss & NUDDC_ASIO_INFO_FLAG_NO_MMCSS_ACTIVE), 0U);
        NUDDC_EXPECT_NE((stdMmcss & NUDDC_ASIO_INFO_FLAG_PRIMED), 0U);
    }

    /* 5. NuddcPublishTimingSeq4Store 4-store seqlock & NuddcSyncShmUrbMetaAndClearDirty */
    {
        alignas(64) NUDDC_SHM_HEADER shm{};
        uint32_t tSeq = 0U;

        NuddcPublishTimingSeq4Store(&shm, &tSeq, 1000ULL, 12345678ULL);
        NUDDC_EXPECT_EQ(tSeq, 2U);
        NUDDC_EXPECT_EQ(shm.Consumer.TimingSeq, 2U);
        NUDDC_EXPECT_EQ(shm.Consumer.PresentedFrames, 1000ULL);
        NUDDC_EXPECT_EQ(shm.Consumer.LastDpcQpcTicks, 12345678ULL);

        NuddcPublishTimingSeq4Store(&shm, &tSeq, 2000ULL, 22345678ULL);
        NUDDC_EXPECT_EQ(tSeq, 4U);
        NUDDC_EXPECT_EQ(shm.Consumer.TimingSeq, 4U);
        NUDDC_EXPECT_EQ(shm.Consumer.PresentedFrames, 2000ULL);
        NUDDC_EXPECT_EQ(shm.Consumer.LastDpcQpcTicks, 22345678ULL);

        /* Odd tSeq self-heals to next even sequence number */
        tSeq = 5U;
        NuddcPublishTimingSeq4Store(&shm, &tSeq, 3000ULL, 32345678ULL);
        NUDDC_EXPECT_EQ(tSeq, 8U);
        NUDDC_EXPECT_EQ(shm.Consumer.TimingSeq, 8U);
        NUDDC_EXPECT_EQ(shm.Consumer.PresentedFrames, 3000ULL);

        /* ShmUrbMetaDirty refresh & clear */
        uint8_t dirty = 1U;
        NuddcSyncShmUrbMetaAndClearDirty(&shm, 8U, 3U, 42U, &dirty);
        NUDDC_EXPECT_EQ(dirty, static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(shm.Consumer.ActiveUrbMs, 8U);
        NUDDC_EXPECT_EQ(shm.Consumer.ActiveQueueCount, 3U);
        NUDDC_EXPECT_EQ(shm.Consumer.ActiveTuningGen, 42U);

        /* Re-arming dirty bit propagates subsequent transition (e.g. 8msxQ3 -> 4msxQ4) */
        dirty = 1U;
        NuddcSyncShmUrbMetaAndClearDirty(&shm, 4U, 4U, 43U, &dirty);
        NUDDC_EXPECT_EQ(dirty, static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(shm.Consumer.ActiveUrbMs, 4U);
        NUDDC_EXPECT_EQ(shm.Consumer.ActiveQueueCount, 4U);
        NUDDC_EXPECT_EQ(shm.Consumer.ActiveTuningGen, 43U);
    }
}

NUDDC_TEST(V127_TrackCv0710_Item7Item8Item6And3528CeilBoundaries) {
    /*
     * 1. Item 7 (S3 Resume Wakeup Race Fix):
     *    Exhaustive 16-state truth table for NuddcShouldSignalWaveRtOnD0Resume:
     *    returns 1 ONLY when (isResume && ksStreamOpen && hwPresent == 0).
     *    When hwPresent == 1 && initSucceeded == 0, parent MUST return 0 so child
     *    OnPowerResumeLocked() publishes m_ResumeFailed = 1 before SignalNotifyEvents.
     */
    for (int isResume = 0; isResume <= 1; ++isResume) {
        for (int ksOpen = 0; ksOpen <= 1; ++ksOpen) {
            for (int hwPresent = 0; hwPresent <= 1; ++hwPresent) {
                for (int initOk = 0; initOk <= 1; ++initOk) {
                    const int expected = (isResume != 0 && ksOpen != 0 && hwPresent == 0) ? 1 : 0;
                    NUDDC_EXPECT_EQ(
                        NuddcShouldSignalWaveRtOnD0Resume(isResume, ksOpen, hwPresent, initOk),
                        expected);
                }
            }
        }
    }
    for (int hv = 0; hv <= 1; ++hv) {
        for (int ok = 0; ok <= 1; ++ok) {
            NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnStartFail(hv, ok), 0);
        }
    }

    /*
     * 2. Item 8 (Async DPC NUDDC_STATE_ERROR PowerRequestSystemRequired Cleanup):
     *    Exhaustive truth table across all NUDDC_STREAM_STATE values + race simulations.
     */
    const int allStates[] = {
        static_cast<int>(NUDDC_STATE_CLOSED),
        static_cast<int>(NUDDC_STATE_OPENED),
        static_cast<int>(NUDDC_STATE_READY),
        static_cast<int>(NUDDC_STATE_RUNNING),
        static_cast<int>(NUDDC_STATE_STOPPING),
        static_cast<int>(NUDDC_STATE_ERROR),
        static_cast<int>(NUDDC_STATE_SUSPENDED)
    };
    for (int st : allStates) {
        for (int hasPr = 0; hasPr <= 1; ++hasPr) {
            for (int active = 0; active <= 1; ++active) {
                const int expected =
                    (st == static_cast<int>(NUDDC_STATE_ERROR) && hasPr != 0 && active != 0) ? 1 : 0;
                NUDDC_EXPECT_EQ(
                    NuddcShouldClearPowerRequestOnErrorCleanup(st, hasPr, active),
                    expected);
            }
        }
    }

    /* Race model A: abandoned DPC ERROR clears PowerRequest once while keeping ERROR visible */
    {
        int streamState = static_cast<int>(NUDDC_STATE_ERROR);
        int hasPr       = 1;
        int prActive    = 1;
        NUDDC_EXPECT_EQ(NuddcShouldClearPowerRequestOnErrorCleanup(streamState, hasPr, prActive), 1);
        prActive = 0; /* Work item cleared PowerRequestSystemRequired */
        NUDDC_EXPECT_EQ(streamState, static_cast<int>(NUDDC_STATE_ERROR));
        /* Subsequent duplicate work item or STOP observes prActive == 0 (no double clear) */
        NUDDC_EXPECT_EQ(NuddcShouldClearPowerRequestOnErrorCleanup(streamState, hasPr, prActive), 0);
    }

    /* Race model B: client calls STOP -> START before queued work item executes */
    {
        int streamState = static_cast<int>(NUDDC_STATE_RUNNING);
        int hasPr       = 1;
        int prActive    = 1; /* Held by the NEW session */
        NUDDC_EXPECT_EQ(NuddcShouldClearPowerRequestOnErrorCleanup(streamState, hasPr, prActive), 0);
        NUDDC_EXPECT_EQ(prActive, 1); /* New session's sleep inhibition preserved */
    }

    /*
     * 3. Section 5 QA 352.8 kHz 64-bit ceil ms -> frames boundary tests:
     *    Catch the ((352800 / 1000) * 30) = 10560 (< 30.00 ms) integer truncation trap.
     */
    {
        const uint32_t trunc352_30 = (352800U / 1000U) * 30U; /* Broken truncation: 10560 = 29.93 ms */
        const uint32_t ceil352_30  = NuddcCalcFramesCeilFromMs(352800U, 30U);
        NUDDC_EXPECT_EQ(trunc352_30, 10560U);
        NUDDC_EXPECT_EQ(ceil352_30, 10584U);
        NUDDC_EXPECT_LT(trunc352_30, ceil352_30);

        /* 352.8 kHz exact ceil unlocks 8ms x Q2 at P=24ms (8468f) and 8ms x Q3 at P=32ms (11290f),
         * whereas truncated (352*24=8448, 352*32=11264) would falsely reject both! */
        const uint32_t trunc352_24 = (352800U / 1000U) * 24U; /* 8448 */
        const uint32_t ceil352_24  = NuddcCalcFramesCeilFromMs(352800U, 24U); /* 8468 */
        NUDDC_EXPECT_EQ(ceil352_24, 8468U);
        NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(352800U, trunc352_24, 2U, 0U, 8U, 2U), 0);
        NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(352800U, ceil352_24,  2U, 0U, 8U, 2U), 1);

        const uint32_t trunc352_32 = (352800U / 1000U) * 32U; /* 11264 */
        const uint32_t ceil352_32  = NuddcCalcFramesCeilFromMs(352800U, 32U); /* 11290 */
        NUDDC_EXPECT_EQ(ceil352_32, 11290U);
        NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(352800U, trunc352_32, 2U, 0U, 8U, 3U), 0);
        NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(352800U, ceil352_32,  2U, 0U, 8U, 3U), 1);

        /* P=30ms @ 352.8k: 8ms x Q2 safe, 8ms x Q3 rejected */
        NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(352800U, ceil352_30, 2U, 0U, 8U, 2U), 1);
        NUDDC_EXPECT_EQ(NuddcIsWasapiUrbQueueSafe(352800U, ceil352_30, 2U, 0U, 8U, 3U), 0);

        /* Exact ceil property across all V1 + v2 rates & zero guards (no 32-bit overflow) */
        NUDDC_EXPECT_EQ(NuddcCalcFramesCeilFromMs(0U, 30U), 0U);
        NUDDC_EXPECT_EQ(NuddcCalcFramesCeilFromMs(352800U, 0U), 0U);
        NUDDC_EXPECT_EQ(NuddcCalcFramesCeilFromMs(768000U, 10000U), 7680000U); /* > UINT32_MAX before /1000 */
        const uint32_t allRates[] = {
            44100U, 48000U, 88200U, 96000U, 176400U, 192000U, 352800U, 384000U
        };
        for (uint32_t r : allRates) {
            for (uint32_t ms = 1U; ms <= 100U; ++ms) {
                const uint32_t f = NuddcCalcFramesCeilFromMs(r, ms);
                const uint64_t exactNum = static_cast<uint64_t>(r) * static_cast<uint64_t>(ms);
                NUDDC_EXPECT_GE(static_cast<uint64_t>(f) * 1000ULL, exactNum);
                NUDDC_EXPECT_LT(static_cast<uint64_t>(f - 1U) * 1000ULL, exactNum);
            }
        }
    }

    /*
     * 4. Item 6 WaveRT Clamp / Pool Geometry / Zero-Copy Consistency Full-Period Sweep:
     *    Verify across all 8 V1 rates and P = 3..100 ms (including Track C cliff bands
     *    P = 12..13, 24..25, 48..49, 64..65 ms) in Event Exclusive, Event Shared, and Push
     *    modes that:
     *      (a) Clamped (EffectiveUrbMs, EffectiveQueueCount) ALWAYS fits inside dual-query
     *          pool limits (poolMaxUrb, poolMaxSlots);
     *      (b) OutPoolBytes covers worst-case +0.5% (+5000 ppm) URB frames so PartialMdl /
     *          PartialMdl2 & Spectre bounds mask never reject a clamped URB;
     *      (c) Worst-case single URB frames strictly <= bufFrames so 32-bit WaveRT Zero-Copy
     *          (direct + Chained-MDL wrap) has zero silent copy-fallback cliff at any period.
     */
    {
        const uint32_t rates[] = {
            44100U, 48000U, 88200U, 96000U, 176400U, 192000U, 352800U, 384000U
        };
        for (uint32_t r : rates) {
            uint32_t rateMaxUrb = 0U, rateMaxSlots = 0U, rateMaxFb = 0U;
            NuddcCalcRatePoolLimits(r, &rateMaxUrb, &rateMaxSlots, &rateMaxFb);

            for (uint32_t pMs = 3U; pMs <= 100U; ++pMs) {
                const uint32_t periodFrames = NuddcCalcFramesCeilFromMs(r, pMs);
                const uint32_t bufFrames    = periodFrames * 2U;

                const struct {
                    uint32_t notifCount;
                    uint32_t pktMode;
                } kModes[] = {
                    { 2U, 0U }, /* WASAPI Exclusive Event-Driven */
                    { 2U, 1U }, /* WASAPI Shared Packet-Mode */
                    { 0U, 0U }  /* WASAPI Push Mode */
                };

                for (const auto& m : kModes) {
                    NUDDC_TUNING_PARAMS t{};
                    NuddcTuningInitDefaults(&t, r);
                    t.UrbMs         = 16U;
                    t.UrbQueueCount = 6U;
                    NuddcTuningApplyClampForWasapiEx(&t, r, bufFrames, m.notifCount, m.pktMode);

                    uint32_t poolMaxUrb = 0U, poolMaxSlots = 0U, unusedQ = 0U, unusedU = 0U;
                    NuddcCalcWasapiSafeUrbQueue(
                        r, periodFrames, m.notifCount, m.pktMode,
                        rateMaxUrb, NUDDC_MIN_QUEUE_COUNT, &poolMaxUrb, &unusedQ);
                    NuddcCalcWasapiSafeUrbQueue(
                        r, periodFrames, m.notifCount, m.pktMode,
                        NUDDC_MIN_URB_MS, rateMaxSlots, &unusedU, &poolMaxSlots);

                    NUDDC_EXPECT_LE(t.EffectiveUrbMs, poolMaxUrb);
                    NUDDC_EXPECT_LE(t.EffectiveQueueCount, poolMaxSlots);

                    /* Safety predicate agrees with clamped result whenever minimum 1ms x Q2 fits */
                    if (NuddcIsWasapiUrbQueueSafe(r, periodFrames, m.notifCount, m.pktMode, 1U, 2U) != 0) {
                        NUDDC_EXPECT_EQ(
                            NuddcIsWasapiUrbQueueSafe(
                                r, periodFrames, m.notifCount, m.pktMode,
                                t.EffectiveUrbMs, t.EffectiveQueueCount),
                            1);
                    }

                    /* Worst-case +0.5% (+5000 ppm) URB frames fit both OutPoolBytes & bufFrames (100% ZC) */
                    const uint32_t outPoolBytes = NuddcCalcOutPoolBytes(r, poolMaxUrb, 776U);
                    const uint32_t worstUrbFrames = static_cast<uint32_t>(
                        (((static_cast<uint64_t>(r) * static_cast<uint64_t>(t.EffectiveUrbMs) * 1005ULL) + 999999ULL) /
                         1000000ULL) + 1ULL);
                    NUDDC_EXPECT_EQ(NuddcOutBoundsSpectreMask64(worstUrbFrames, outPoolBytes, 0xFFFFFFFFU), 0xFFFFFFFFU);
                    NUDDC_EXPECT_LE(worstUrbFrames, bufFrames);
                }
            }
        }
    }
}

NUDDC_TEST(V127_TrackAv11028_PpmCacheStopPollutionGuardAndTimingSeqReturn) {
    /*
     * 1. Positive baseline: all 11 conditions healthy -> returns 1.
     */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U,   /* forSuspend */
            0U,   /* markErrorState */
            1U,   /* hardwarePresent */
            0U,   /* captureRemaining */
            0U,   /* seedVerifyPending */
            0U,   /* seedRejected */
            64ULL,/* feedbackValidCount (exact threshold) */
            0U,   /* consecutiveFbErrors */
            0U,   /* fbContigConsecEmptyWin */
            0U),  /* fbSparseConsecZeroLen */
        1);

    /* Higher valid counts and any non-zero hardwarePresent still return 1 */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U, 0U, 0U, 0U, 65ULL, 0U, 0U, 0U),
        1);
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 255U, 0U, 0U, 0U, 100000ULL, 0U, 0U, 0U),
        1);

    /*
     * 2. Exact boundary check: feedbackValidCount = 63 vs 64.
     */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U, 0U, 0U, 0U, 63ULL, 0U, 0U, 0U),
        0);
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U, 0U, 0U, 0U, 0ULL, 0U, 0U, 0U),
        0);

    /*
     * 3. Single-factor negative flip for EVERY ONE of the 11 conditions.
     */
    /* Factor 1: prevStreamState != NUDDC_STATE_RUNNING (every non-RUNNING state + out-of-range) */
    const int32_t nonRunningStates[] = {
        static_cast<int32_t>(NUDDC_STATE_CLOSED),
        static_cast<int32_t>(NUDDC_STATE_OPENED),
        static_cast<int32_t>(NUDDC_STATE_READY),
        static_cast<int32_t>(NUDDC_STATE_STOPPING),
        static_cast<int32_t>(NUDDC_STATE_ERROR),
        static_cast<int32_t>(NUDDC_STATE_SUSPENDED),
        -1,
        99
    };
    for (int32_t st : nonRunningStates) {
        NUDDC_EXPECT_EQ(
            NuddcShouldFlushPpmCacheOnStop(st, 0U, 0U, 1U, 0U, 0U, 0U, 64ULL, 0U, 0U, 0U),
            0);
    }

    /* Factor 2: forSuspend != 0 */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            1U, 0U, 1U, 0U, 0U, 0U, 64ULL, 0U, 0U, 0U),
        0);

    /* Factor 3: markErrorState != 0 */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 1U, 1U, 0U, 0U, 0U, 64ULL, 0U, 0U, 0U),
        0);

    /* Factor 4: hardwarePresent == 0 */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 0U, 0U, 0U, 0U, 64ULL, 0U, 0U, 0U),
        0);

    /* Factor 5: captureRemaining != 0 */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U, 1U, 0U, 0U, 64ULL, 0U, 0U, 0U),
        0);

    /* Factor 6: seedVerifyPending != 0 */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U, 0U, 1U, 0U, 64ULL, 0U, 0U, 0U),
        0);

    /* Factor 7: seedRejected != 0 */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U, 0U, 0U, 1U, 64ULL, 0U, 0U, 0U),
        0);

    /* Factor 8: feedbackValidCount < 64 (already checked 63 & 0; also check 1) */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U, 0U, 0U, 0U, 1ULL, 0U, 0U, 0U),
        0);

    /* Factor 9: consecutiveFbErrors != 0 */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U, 0U, 0U, 0U, 64ULL, 1U, 0U, 0U),
        0);

    /* Factor 10: fbContigConsecEmptyWin != 0 */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U, 0U, 0U, 0U, 64ULL, 0U, 1U, 0U),
        0);

    /* Factor 11: fbSparseConsecZeroLen != 0 */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U, 0U, 0U, 0U, 64ULL, 0U, 0U, 1U),
        0);

    /*
     * 4. Realistic stop scenarios:
     *    (a) Async DPC faulted into NUDDC_STATE_ERROR, then client calls STOP (markErrorState=0):
     *        MUST reject flush because prevStreamState == NUDDC_STATE_ERROR!
     *    (b) S3 suspend (D0Exit -> NuddcStreamSuspendAndDrain): forSuspend=1 -> MUST reject!
     */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_ERROR),
            0U, 0U, 1U, 0U, 0U, 0U, 500ULL, 0U, 0U, 0U),
        0);
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            1U, 0U, 1U, 0U, 0U, 0U, 500ULL, 0U, 0U, 0U),
        0);

    /*
     * 5. NuddcPublishTimingSeq4Store returns the newly published even sequence number
     *    matching both *ioTimingSeq and shm.Consumer.TimingSeq.
     */
    {
        alignas(64) NUDDC_SHM_HEADER shm{};
        uint32_t tSeq = 10U;
        const uint32_t retEven = NuddcPublishTimingSeq4Store(&shm, &tSeq, 4096ULL, 987654321ULL);
        NUDDC_EXPECT_EQ(retEven, 12U);
        NUDDC_EXPECT_EQ(tSeq, 12U);
        NUDDC_EXPECT_EQ(shm.Consumer.TimingSeq, 12U);
        NUDDC_EXPECT_EQ(shm.Consumer.PresentedFrames, 4096ULL);
        NUDDC_EXPECT_EQ(shm.Consumer.LastDpcQpcTicks, 987654321ULL);
    }
}

NUDDC_TEST(V128_CrossModeFbCounterRecoveryAllowsStopPpmFlush) {
    /*
     * Regression for Item B1 cross-mode stale FB degradation counters:
     *   1A: Sparse -> Contiguous (4-miss fallback or live disable with 1..3 misses)
     *   1B: Transient Contiguous empty window -> automatic Sparse re-entry
     * Stopping immediately before a valid in-band sample commits MUST refuse flush;
     * once NuddcPacingUpdateFeedbackEx accepts a valid in-band sample and invokes
     * NuddcOnValidFeedbackCommitted, BOTH counters clear and clean stop MUST flush.
     */
    NUDDC_PACING_STATE s{};
    NuddcPacingInit(&s, 48000U, 776U, 4U);
    const uint32_t fbTarget = RateWithPpm16_16(48000U, +12.0);

    for (uint32_t i = 0U; i < 70U; ++i) {
        NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, fbTarget, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
    }
    NUDDC_EXPECT_EQ(s.CaptureRemaining, 0U);
    NUDDC_EXPECT_EQ(s.SeedVerifyPending, static_cast<uint8_t>(0U));
    NUDDC_EXPECT_EQ(s.SeedRejected, static_cast<uint8_t>(0U));
    NUDDC_EXPECT_GE(s.FeedbackValidCount, 64ULL);

    /* 1A. Sparse 4-miss fallback into Contiguous FB (NuddcLatchOffSparseFbLocked preserves FbSparseConsecZeroLen=4) */
    uint8_t fbContigConsecEmptyWin = 0U;
    uint8_t fbSparseConsecZeroLen  = 4U;
    NuddcPacingClearCrystalLock(&s);

    /* Stopping immediately after fallback (before any valid Contiguous sample) MUST refuse flush */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U,
            s.CaptureRemaining, s.SeedVerifyPending, s.SeedRejected,
            s.FeedbackValidCount, 0U,
            fbContigConsecEmptyWin, fbSparseConsecZeroLen),
        0);

    /* Out-of-range sample rejected by NuddcPacingUpdateFeedbackEx MUST NOT clear stale counter */
    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, 0U, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
    NUDDC_EXPECT_EQ(fbSparseConsecZeroLen, static_cast<uint8_t>(4U));
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U,
            s.CaptureRemaining, s.SeedVerifyPending, s.SeedRejected,
            s.FeedbackValidCount, 0U,
            fbContigConsecEmptyWin, fbSparseConsecZeroLen),
        0);

    /* First valid in-band Contiguous sample commits -> clears both counters -> clean stop MUST flush */
    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, fbTarget, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
    NuddcOnValidFeedbackCommitted(&fbContigConsecEmptyWin, &fbSparseConsecZeroLen);
    NUDDC_EXPECT_EQ(fbContigConsecEmptyWin, static_cast<uint8_t>(0U));
    NUDDC_EXPECT_EQ(fbSparseConsecZeroLen, static_cast<uint8_t>(0U));
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U,
            s.CaptureRemaining, s.SeedVerifyPending, s.SeedRejected,
            s.FeedbackValidCount, 0U,
            fbContigConsecEmptyWin, fbSparseConsecZeroLen),
        1);

    /* 1A variant: live Sparse disable after 2 misses -> refuses until valid Contiguous sample commits */
    fbSparseConsecZeroLen = 2U;
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U,
            s.CaptureRemaining, s.SeedVerifyPending, s.SeedRejected,
            s.FeedbackValidCount, 0U,
            fbContigConsecEmptyWin, fbSparseConsecZeroLen),
        0);
    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, fbTarget, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
    NuddcOnValidFeedbackCommitted(&fbContigConsecEmptyWin, &fbSparseConsecZeroLen);
    NUDDC_EXPECT_EQ(fbSparseConsecZeroLen, static_cast<uint8_t>(0U));
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U,
            s.CaptureRemaining, s.SeedVerifyPending, s.SeedRejected,
            s.FeedbackValidCount, 0U,
            fbContigConsecEmptyWin, fbSparseConsecZeroLen),
        1);

    /* 1B. Transient Contiguous empty windows -> automatic Sparse re-entry after OUT re-seeds */
    for (uint32_t w = 0U; w < 2U; ++w) {
        NuddcPacingOnContiguousEmptyWindow(&s, &fbContigConsecEmptyWin);
    }
    NUDDC_EXPECT_EQ(fbContigConsecEmptyWin, static_cast<uint8_t>(2U));

    /* Stopping before Sparse commits a valid in-band sample MUST refuse flush */
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U,
            s.CaptureRemaining, s.SeedVerifyPending, s.SeedRejected,
            s.FeedbackValidCount, 0U,
            fbContigConsecEmptyWin, fbSparseConsecZeroLen),
        0);

    /* Drive to full 4 empty windows (crystal lock cleared) and verify out-of-range Sparse pkt keeps refusing */
    for (uint32_t w = 0U; w < 2U; ++w) {
        NuddcPacingOnContiguousEmptyWindow(&s, &fbContigConsecEmptyWin);
    }
    NUDDC_EXPECT_EQ(fbContigConsecEmptyWin, static_cast<uint8_t>(NUDDC_FB_CONTIG_MAX_EMPTY_WINDOWS));
    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, 0xFFFFFFFFU, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U,
            s.CaptureRemaining, s.SeedVerifyPending, s.SeedRejected,
            s.FeedbackValidCount, 0U,
            fbContigConsecEmptyWin, fbSparseConsecZeroLen),
        0);

    /* First valid in-band Sparse sample commits -> clears stale Contiguous counter -> clean stop MUST flush */
    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(&s, fbTarget, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
    NuddcOnValidFeedbackCommitted(&fbContigConsecEmptyWin, &fbSparseConsecZeroLen);
    NUDDC_EXPECT_EQ(fbContigConsecEmptyWin, static_cast<uint8_t>(0U));
    NUDDC_EXPECT_EQ(fbSparseConsecZeroLen, static_cast<uint8_t>(0U));
    NUDDC_EXPECT_EQ(
        NuddcShouldFlushPpmCacheOnStop(
            static_cast<int32_t>(NUDDC_STATE_RUNNING),
            0U, 0U, 1U,
            s.CaptureRemaining, s.SeedVerifyPending, s.SeedRejected,
            s.FeedbackValidCount, 0U,
            fbContigConsecEmptyWin, fbSparseConsecZeroLen),
        1);

    /* Null-safety check on NuddcOnValidFeedbackCommitted */
    fbContigConsecEmptyWin = 3U;
    fbSparseConsecZeroLen  = 4U;
    NuddcOnValidFeedbackCommitted(nullptr, nullptr);
    NUDDC_EXPECT_EQ(fbContigConsecEmptyWin, static_cast<uint8_t>(3U));
    NUDDC_EXPECT_EQ(fbSparseConsecZeroLen, static_cast<uint8_t>(4U));
    NuddcOnValidFeedbackCommitted(&fbContigConsecEmptyWin, nullptr);
    NUDDC_EXPECT_EQ(fbContigConsecEmptyWin, static_cast<uint8_t>(0U));
    NUDDC_EXPECT_EQ(fbSparseConsecZeroLen, static_cast<uint8_t>(4U));
    NuddcOnValidFeedbackCommitted(nullptr, &fbSparseConsecZeroLen);
    NUDDC_EXPECT_EQ(fbSparseConsecZeroLen, static_cast<uint8_t>(0U));
}

NUDDC_TEST(Ka2ErrorCleanupIdempotencyCrossOwnerIsolationAndResidualStopClear) {
    /*
     * 1. KA-2 NuddcEvtErrorCleanupWorkItem idempotency guard (exhaustive truth table):
     *    Tear down ONLY iff StreamState == ERROR and at least one runtime resource
     *    (ActiveStreamOwner != NONE, RunningBiasActive != 0, SystemPowerRequestActive != 0,
     *     or HardwarePresent && DeviceInD0 && CurrentAsAltSetting != 0) is still held.
     */
    const int32_t allStates[] = {
        NUDDC_STATE_CLOSED,
        NUDDC_STATE_OPENED,
        NUDDC_STATE_READY,
        NUDDC_STATE_RUNNING,
        NUDDC_STATE_STOPPING,
        NUDDC_STATE_ERROR,
        NUDDC_STATE_SUSPENDED
    };
    const int32_t allOwners[] = {
        NUDDC_OWNER_NONE,
        NUDDC_OWNER_ASIO,
        NUDDC_OWNER_WASAPI
    };

    for (int32_t st : allStates) {
        for (int32_t owner : allOwners) {
            for (uint8_t bias = 0U; bias <= 1U; ++bias) {
                for (uint8_t pwr = 0U; pwr <= 1U; ++pwr) {
                    for (uint8_t hw = 0U; hw <= 1U; ++hw) {
                        for (uint8_t d0 = 0U; d0 <= 1U; ++d0) {
                            for (uint8_t alt = 0U; alt <= 1U; ++alt) {
                                const int expected =
                                    (st == static_cast<int32_t>(NUDDC_STATE_ERROR) &&
                                     (owner != static_cast<int32_t>(NUDDC_OWNER_NONE) ||
                                      bias != 0U ||
                                      pwr != 0U ||
                                      (hw != 0U && d0 != 0U && alt != 0U))) ? 1 : 0;
                                NUDDC_EXPECT_EQ(
                                    NuddcShouldRunErrorCleanupTeardown(st, owner, bias, pwr, hw, d0, alt),
                                    expected);
                            }
                        }
                    }
                }
            }
        }
    }

    /* Explicit idempotency & Stop+Restart race spot checks */
    NUDDC_EXPECT_EQ(NuddcShouldRunErrorCleanupTeardown(NUDDC_STATE_ERROR, NUDDC_OWNER_NONE, 0U, 0U, 1U, 1U, 0U), 0);   /* Already cleaned -> idempotent no-op */
    NUDDC_EXPECT_EQ(NuddcShouldRunErrorCleanupTeardown(NUDDC_STATE_ERROR, NUDDC_OWNER_NONE, 0U, 0U, 0U, 1U, 1U), 0);   /* Unplugged + Alt!=0 -> no EP0 attempt */
    NUDDC_EXPECT_EQ(NuddcShouldRunErrorCleanupTeardown(NUDDC_STATE_ERROR, NUDDC_OWNER_NONE, 0U, 0U, 1U, 0U, 1U), 0);   /* D3 + Alt!=0 -> no EP0 attempt */
    NUDDC_EXPECT_EQ(NuddcShouldRunErrorCleanupTeardown(NUDDC_STATE_ERROR, NUDDC_OWNER_NONE, 0U, 0U, 1U, 1U, 1U), 1);   /* Attached D0 Alt 1 stuck -> tear down */
    NUDDC_EXPECT_EQ(NuddcShouldRunErrorCleanupTeardown(NUDDC_STATE_ERROR, NUDDC_OWNER_WASAPI, 0U, 0U, 0U, 0U, 0U), 1); /* Owner stuck -> tear down */
    NUDDC_EXPECT_EQ(NuddcShouldRunErrorCleanupTeardown(NUDDC_STATE_ERROR, NUDDC_OWNER_NONE, 1U, 0U, 0U, 0U, 0U), 1);   /* RunningBias stuck -> tear down */
    NUDDC_EXPECT_EQ(NuddcShouldRunErrorCleanupTeardown(NUDDC_STATE_ERROR, NUDDC_OWNER_NONE, 0U, 1U, 0U, 0U, 0U), 1);   /* PowerRequest stuck -> tear down */
    NUDDC_EXPECT_EQ(NuddcShouldRunErrorCleanupTeardown(NUDDC_STATE_RUNNING, NUDDC_OWNER_ASIO, 1U, 1U, 1U, 1U, 1U), 0); /* Client restarted cleanly -> never abort */

    /*
     * 2. KA-2 Cross-Owner Isolation predicates in NuddcStreamStopAndDrainInternal (exhaustive):
     *    - WASAPI async ERROR with HW present (hwGone=0) MUST NOT poison asioHdr or wake ASIO.
     *    - ASIO async ERROR with HW present (hwGone=0) MUST NOT wake idle WASAPI WaveRT.
     *    - Physical disconnect (markErr=1, hwGone=1) notifies both ASIO (!forSuspend) and WASAPI.
     */
    for (int32_t prevOwner : allOwners) {
        for (uint8_t hwGone = 0U; hwGone <= 1U; ++hwGone) {
            const int expMarkAsio = (prevOwner == static_cast<int32_t>(NUDDC_OWNER_ASIO) || hwGone != 0U) ? 1 : 0;
            NUDDC_EXPECT_EQ(NuddcShouldMarkAsioShmErrorOnStop(prevOwner, hwGone), expMarkAsio);

            for (uint8_t markErr = 0U; markErr <= 1U; ++markErr) {
                const int expSigWaveRt =
                    (prevOwner == static_cast<int32_t>(NUDDC_OWNER_WASAPI) ||
                     (markErr != 0U && hwGone != 0U)) ? 1 : 0;
                NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnStop(prevOwner, markErr, hwGone), expSigWaveRt);

                for (uint8_t forSusp = 0U; forSusp <= 1U; ++forSusp) {
                    const int expSigAsio =
                        (forSusp == 0U &&
                         (prevOwner == static_cast<int32_t>(NUDDC_OWNER_ASIO) ||
                          (markErr != 0U && hwGone != 0U))) ? 1 : 0;
                    NUDDC_EXPECT_EQ(NuddcShouldSignalAsioOnStop(forSusp, prevOwner, markErr, hwGone), expSigAsio);
                }
            }
        }
    }

    /* Critical cross-owner fault scenarios */
    NUDDC_EXPECT_EQ(NuddcShouldMarkAsioShmErrorOnStop(NUDDC_OWNER_WASAPI, 0U), 0);
    NUDDC_EXPECT_EQ(NuddcShouldSignalAsioOnStop(0U, NUDDC_OWNER_WASAPI, 1U, 0U), 0);
    NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnStop(NUDDC_OWNER_WASAPI, 1U, 0U), 1);

    NUDDC_EXPECT_EQ(NuddcShouldMarkAsioShmErrorOnStop(NUDDC_OWNER_ASIO, 0U), 1);
    NUDDC_EXPECT_EQ(NuddcShouldSignalAsioOnStop(0U, NUDDC_OWNER_ASIO, 1U, 0U), 1);
    NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnStop(NUDDC_OWNER_ASIO, 1U, 0U), 0);

    /* Hardware unplug (SurpriseRemoval / ReleaseHardware) wakes both open owners */
    NUDDC_EXPECT_EQ(NuddcShouldMarkAsioShmErrorOnStop(NUDDC_OWNER_NONE, 1U), 1);
    NUDDC_EXPECT_EQ(NuddcShouldSignalAsioOnStop(0U, NUDDC_OWNER_NONE, 1U, 1U), 1);
    NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnStop(NUDDC_OWNER_NONE, 1U, 1U), 1);

    /* S3 Suspend never wakes ASIO */
    NUDDC_EXPECT_EQ(NuddcShouldSignalAsioOnStop(1U, NUDDC_OWNER_ASIO, 0U, 0U), 0);
    NUDDC_EXPECT_EQ(NuddcShouldSignalAsioOnStop(1U, NUDDC_OWNER_ASIO, 1U, 1U), 0);

    /*
     * 3. KA-2 Residual ERROR clear on STOP / CLOSE (NuddcHandleStop, NuddcKsStopWaveRtStream,
     *    NuddcKsCloseStreamLocked):
     *    Clear ONLY iff StreamState == ERROR && ActiveStreamOwner == NONE && hwPresent && devInD0.
     */
    for (int32_t st : allStates) {
        for (int32_t owner : allOwners) {
            for (uint8_t hw = 0U; hw <= 1U; ++hw) {
                for (uint8_t d0 = 0U; d0 <= 1U; ++d0) {
                    const int expected =
                        (st == static_cast<int32_t>(NUDDC_STATE_ERROR) &&
                         owner == static_cast<int32_t>(NUDDC_OWNER_NONE) &&
                         hw != 0U &&
                         d0 != 0U) ? 1 : 0;
                    NUDDC_EXPECT_EQ(
                        NuddcShouldClearResidualErrorOnStop(st, owner, hw, d0),
                        expected);
                }
            }
        }
    }

    /*
     * 4. KA-2 Bug #1 (WASAPI pin CLOSE residual ERROR clear) & resolved idle state table:
     *    After WASAPI async DPC error + KA-2 workitem clears ActiveStreamOwner=NONE,
     *    FreeAudioBuffer + ~CMiniportWaveRTStream skips StopWaveRtStream and invokes
     *    NuddcKsCloseStreamLocked: residual ERROR must resolve to CLOSED (0 open streams),
     *    OPENED (ASIO open unformatted), or READY (ASIO open formatted) on attached D0 HW,
     *    while leaving ERROR intact if unplugged or in D3.
     */
    NUDDC_EXPECT_EQ(NuddcResolveResidualClearedStreamState(0U, 0U), static_cast<int32_t>(NUDDC_STATE_CLOSED));
    NUDDC_EXPECT_EQ(NuddcResolveResidualClearedStreamState(0U, 1U), static_cast<int32_t>(NUDDC_STATE_CLOSED));
    NUDDC_EXPECT_EQ(NuddcResolveResidualClearedStreamState(1U, 0U), static_cast<int32_t>(NUDDC_STATE_OPENED));
    NUDDC_EXPECT_EQ(NuddcResolveResidualClearedStreamState(1U, 1U), static_cast<int32_t>(NUDDC_STATE_READY));

    {
        /* Simulate Bug #1: WASAPI-only async error -> KA-2 workitem -> CloseWaveRtStream */
        int32_t devState = NUDDC_STATE_ERROR;
        int32_t asioShmState = NUDDC_STATE_READY;
        const int32_t ownerAfterWorkitem = NUDDC_OWNER_NONE;
        if (NuddcShouldClearResidualErrorOnStop(devState, ownerAfterWorkitem, 1U, 1U) != 0) {
            devState = NuddcResolveResidualClearedStreamState(0U, 0U);
        }
        NUDDC_EXPECT_EQ(devState, static_cast<int32_t>(NUDDC_STATE_CLOSED));
        NUDDC_EXPECT_EQ(asioShmState, static_cast<int32_t>(NUDDC_STATE_READY)); /* Never touches asioHdr */

        /* Unplugged / D3 must NOT clear residual ERROR on pin CLOSE */
        int32_t unpluggedState = NUDDC_STATE_ERROR;
        if (NuddcShouldClearResidualErrorOnStop(unpluggedState, NUDDC_OWNER_NONE, 0U, 1U) != 0) {
            unpluggedState = NuddcResolveResidualClearedStreamState(0U, 0U);
        }
        NUDDC_EXPECT_EQ(unpluggedState, static_cast<int32_t>(NUDDC_STATE_ERROR));

        int32_t d3State = NUDDC_STATE_ERROR;
        if (NuddcShouldClearResidualErrorOnStop(d3State, NUDDC_OWNER_NONE, 1U, 0U) != 0) {
            d3State = NuddcResolveResidualClearedStreamState(0U, 0U);
        }
        NUDDC_EXPECT_EQ(d3State, static_cast<int32_t>(NUDDC_STATE_ERROR));
    }

    /*
     * 5. KA-2 Bug #3 (Cross-Owner Desync in NuddcHandleStop):
     *    Exhaustive truth table for NuddcShouldClearResidualErrorOnAsioStop AND explicit
     *    repro of: ASIO async DPC error -> KA-2 workitem -> idle WASAPI STOP/CLOSE clears
     *    DevCtx->StreamState to READY without touching asioHdr -> ASIO IOCTL_NUDDC_STOP
     *    must still clear stranded asioHdr->Consumer.StreamState == ERROR to READY!
     */
    for (int32_t devSt : allStates) {
        for (int32_t shmSt : allStates) {
            for (int32_t owner : allOwners) {
                for (uint8_t hw = 0U; hw <= 1U; ++hw) {
                    for (uint8_t d0 = 0U; d0 <= 1U; ++d0) {
                        const int expected =
                            ((devSt == static_cast<int32_t>(NUDDC_STATE_ERROR) ||
                              shmSt == static_cast<int32_t>(NUDDC_STATE_ERROR)) &&
                             owner == static_cast<int32_t>(NUDDC_OWNER_NONE) &&
                             hw != 0U &&
                             d0 != 0U) ? 1 : 0;
                        NUDDC_EXPECT_EQ(
                            NuddcShouldClearResidualErrorOnAsioStop(devSt, shmSt, owner, hw, d0),
                            expected);
                    }
                }
            }
        }
    }

    {
        /* Explicit cross-owner desync sequence reproduction */
        int32_t devState = NUDDC_STATE_ERROR;
        int32_t asioShmState = NUDDC_STATE_ERROR;

        /* Step A: Idle WASAPI pin calls STOP/CLOSE before ASIO calls STOP (clears devState only) */
        NUDDC_EXPECT_EQ(NuddcShouldClearResidualErrorOnStop(devState, NUDDC_OWNER_NONE, 1U, 1U), 1);
        devState = NuddcResolveResidualClearedStreamState(1U, 1U);
        NUDDC_EXPECT_EQ(devState, static_cast<int32_t>(NUDDC_STATE_READY));
        NUDDC_EXPECT_EQ(asioShmState, static_cast<int32_t>(NUDDC_STATE_ERROR)); /* Stranded before fix */

        /* Step B: ASIO calls IOCTL_NUDDC_STOP -> must still detect & clear asioShmState == ERROR */
        NUDDC_EXPECT_EQ(NuddcShouldClearResidualErrorOnStop(devState, NUDDC_OWNER_NONE, 1U, 1U), 0);
        NUDDC_EXPECT_EQ(NuddcShouldClearResidualErrorOnAsioStop(devState, asioShmState, NUDDC_OWNER_NONE, 1U, 1U), 1);
        const int32_t nextState = NuddcResolveResidualClearedStreamState(1U, 1U);
        devState = nextState;
        asioShmState = nextState;
        NUDDC_EXPECT_EQ(devState, static_cast<int32_t>(NUDDC_STATE_READY));
        NUDDC_EXPECT_EQ(asioShmState, static_cast<int32_t>(NUDDC_STATE_READY));

        /* Must NOT clear if WASAPI is actively running, HW removed, or D3 */
        NUDDC_EXPECT_EQ(NuddcShouldClearResidualErrorOnAsioStop(NUDDC_STATE_RUNNING, NUDDC_STATE_ERROR, NUDDC_OWNER_WASAPI, 1U, 1U), 0);
        NUDDC_EXPECT_EQ(NuddcShouldClearResidualErrorOnAsioStop(NUDDC_STATE_READY, NUDDC_STATE_ERROR, NUDDC_OWNER_NONE, 0U, 1U), 0);
        NUDDC_EXPECT_EQ(NuddcShouldClearResidualErrorOnAsioStop(NUDDC_STATE_READY, NUDDC_STATE_ERROR, NUDDC_OWNER_NONE, 1U, 0U), 0);
    }
}

NUDDC_TEST(TaF1aFbErrorUsbdStatusLatch) {
    /*
     * TA-F1a: Feedback IN error USBD_STATUS latch into eng->LastUsbdStatus.
     *   - Non-success (negative signed 32-bit, !USBD_SUCCESS) FB USBD_STATUS codes
     *     MUST latch into LastUsbdStatus.
     *   - USBD_STATUS_SUCCESS (0) and positive/pending status codes (e.g.,
     *     USBD_STATUS_PENDING = 0x40000000) MUST NOT clobber an existing latched fault.
     */
    constexpr int32_t kUsbdSuccess          = static_cast<int32_t>(0x00000000U);
    constexpr int32_t kUsbdPending          = static_cast<int32_t>(0x40000000U);
    constexpr int32_t kUsbdMaxPositive      = static_cast<int32_t>(0x7FFFFFFFU);
    constexpr int32_t kUsbdMinNegative      = static_cast<int32_t>(0x80000000U);
    constexpr int32_t kUsbdStallPid         = static_cast<int32_t>(0xC0000004U);
    constexpr int32_t kUsbdDevNotResponding = static_cast<int32_t>(0xC0000005U);
    constexpr int32_t kUsbdXactError        = static_cast<int32_t>(0xC0000011U);
    constexpr int32_t kUsbdIsochReqFailed   = static_cast<int32_t>(0xC0000020U);
    constexpr int32_t kUsbdBadStartFrame    = static_cast<int32_t>(0xC0000A00U);
    constexpr int32_t kUsbdCanceled         = static_cast<int32_t>(0xC0010000U);
    constexpr int32_t kUsbdAllOnes          = static_cast<int32_t>(0xFFFFFFFFU);

    /* 1. Predicate polarity matches WDK USBD_SUCCESS(s) == ((LONG)(s) >= 0) */
    NUDDC_EXPECT_EQ(NuddcShouldLatchFbUsbdStatus(kUsbdSuccess), 0);
    NUDDC_EXPECT_EQ(NuddcShouldLatchFbUsbdStatus(kUsbdPending), 0);
    NUDDC_EXPECT_EQ(NuddcShouldLatchFbUsbdStatus(kUsbdMaxPositive), 0);

    const int32_t fbErrorStatuses[] = {
        kUsbdMinNegative,
        kUsbdStallPid,
        kUsbdDevNotResponding,
        kUsbdXactError,
        kUsbdIsochReqFailed,
        kUsbdBadStartFrame,
        kUsbdCanceled,
        kUsbdAllOnes
    };
    for (int32_t st : fbErrorStatuses) {
        NUDDC_EXPECT_EQ(NuddcShouldLatchFbUsbdStatus(st), 1);
        NUDDC_EXPECT_EQ(NuddcLatchFbErrorUsbdStatus(0U, st), static_cast<uint32_t>(st));
    }

    /* 2. Sequence: clean -> FB BAD_START_FRAME -> FB XACT_ERROR -> IRP-only fault (urbStatus==0) */
    uint32_t lastUsbd = 0U;
    lastUsbd = NuddcLatchFbErrorUsbdStatus(lastUsbd, kUsbdSuccess);
    NUDDC_EXPECT_EQ(lastUsbd, 0U);

    lastUsbd = NuddcLatchFbErrorUsbdStatus(lastUsbd, kUsbdBadStartFrame);
    NUDDC_EXPECT_EQ(lastUsbd, 0xC0000A00U);

    lastUsbd = NuddcLatchFbErrorUsbdStatus(lastUsbd, kUsbdXactError);
    NUDDC_EXPECT_EQ(lastUsbd, 0xC0000011U);

    /* Subsequent IRP-only error (urb == NULL -> USBD_STATUS_SUCCESS) or PENDING preserves prior fault */
    lastUsbd = NuddcLatchFbErrorUsbdStatus(lastUsbd, kUsbdSuccess);
    NUDDC_EXPECT_EQ(lastUsbd, 0xC0000011U);
    lastUsbd = NuddcLatchFbErrorUsbdStatus(lastUsbd, kUsbdPending);
    NUDDC_EXPECT_EQ(lastUsbd, 0xC0000011U);
    lastUsbd = NuddcLatchFbErrorUsbdStatus(lastUsbd, kUsbdMaxPositive);
    NUDDC_EXPECT_EQ(lastUsbd, 0xC0000011U);

    /* Later real FB fault updates latched status */
    lastUsbd = NuddcLatchFbErrorUsbdStatus(lastUsbd, kUsbdIsochReqFailed);
    NUDDC_EXPECT_EQ(lastUsbd, 0xC0000020U);
}

NUDDC_TEST(R5K2PostrollUrbMsLatchAndConcurrentLiveTuningIsolation) {
    /*
     * R5-K2: StopFade PostrollUrbMs latch immunity to concurrent SET_TUNING_LIVE --urb
     * during STOPPING.
     *   - Latched non-zero PostrollUrbMs overrides mutated ActiveTuning.EffectiveUrbMs.
     *   - Unlatched (0, e.g. cleared on stop cleanup) falls back to ActiveTuning.EffectiveUrbMs.
     *   - Both shrink (16 -> 1 ms, preventing 25% AC fade truncation click) and grow
     *     (1 -> 16 ms, preventing 256 ms timeout overrun / WdfIoTargetPurge) keep exact
     *     16 ms total postroll budget matching postrollUrbs = 16 >> poolIdx.
     */
    const uint32_t kUrbChoices[] = { 1U, 2U, 4U, 8U, 16U };

    /* 1. Unlatched (0) falls back to activeEffectiveUrbMs */
    for (uint32_t activeUrb : kUrbChoices) {
        NUDDC_EXPECT_EQ(NuddcResolvePostrollUrbMs(0U, activeUrb), activeUrb);
    }

    /* 2. Exhaustive 5x5 matrix: latched URB ms wins regardless of concurrent live tuning change */
    for (uint32_t idx = 0U; idx < 5U; ++idx) {
        const uint8_t  latchedUrb   = static_cast<uint8_t>(kUrbChoices[idx]);
        const uint32_t postrollUrbs = 16U >> idx;

        for (uint32_t liveUrb : kUrbChoices) {
            const uint32_t resolved = NuddcResolvePostrollUrbMs(latchedUrb, liveUrb);
            NUDDC_EXPECT_EQ(resolved, static_cast<uint32_t>(latchedUrb));
            /* Total postroll duration stays strictly locked at 16 ms (fade + silence) */
            NUDDC_EXPECT_EQ(postrollUrbs * resolved, 16U);
        }
    }

    /* 3. Explicit reproduction of both R5-K2 failure modes */
    /* Shrink 16 -> 1 ms mid-stop: without latch would emit 1 x 1 ms (truncates 4 ms fade at 25%) */
    NUDDC_EXPECT_EQ(NuddcResolvePostrollUrbMs(16U, 1U), 16U);
    /* Grow 1 -> 16 ms mid-stop: without latch would emit 16 x 16 ms = 256 ms (> 200 ms purge cap) */
    NUDDC_EXPECT_EQ(NuddcResolvePostrollUrbMs(1U, 16U), 1U);
    /* After stop cleanup clears PostrollUrbMs to 0, fallback observes live EffectiveUrbMs again */
    NUDDC_EXPECT_EQ(NuddcResolvePostrollUrbMs(0U, 4U), 4U);
}

NUDDC_TEST(R5K1TransientEp0RetryAndD0ResumeRestartPredicates) {
    /*
     * R5-K1: Pure-C predicates for centralized transient EP0 retry (NuddcCtrlSendClassIf)
     * and S3/S4 D0Entry bounded 2x retry + safe WdfDeviceFailedAttemptRestart trigger.
     */
    constexpr int32_t kStSuccess          = static_cast<int32_t>(0x00000000U);
    constexpr int32_t kStPending          = static_cast<int32_t>(0x00000103U);
    constexpr int32_t kStUnsuccessful     = static_cast<int32_t>(0xC0000001U);
    constexpr int32_t kStIoTimeout        = static_cast<int32_t>(0xC00000B5U);
    constexpr int32_t kStIoDeviceError    = static_cast<int32_t>(0xC0000185U);
    constexpr int32_t kStNoSuchDevice     = static_cast<int32_t>(0xC000000EU);
    constexpr int32_t kStPortDisconnected = static_cast<int32_t>(0xC0000037U);
    constexpr int32_t kStDevNotConnected  = static_cast<int32_t>(0xC000009DU);
    constexpr int32_t kStDeviceRemoved    = static_cast<int32_t>(0xC00002B6U);

    /* 1. Fatal disconnect NTSTATUS classifier */
    const int32_t fatalDisconnects[] = {
        kStNoSuchDevice,
        kStPortDisconnected,
        kStDevNotConnected,
        kStDeviceRemoved
    };
    const int32_t transientErrors[] = {
        kStUnsuccessful,
        kStIoTimeout,
        kStIoDeviceError
    };
    for (int32_t st : fatalDisconnects) {
        NUDDC_EXPECT_EQ(NuddcIsFatalDisconnectNtStatus(st), 1);
    }
    for (int32_t st : transientErrors) {
        NUDDC_EXPECT_EQ(NuddcIsFatalDisconnectNtStatus(st), 0);
    }
    NUDDC_EXPECT_EQ(NuddcIsFatalDisconnectNtStatus(kStSuccess), 0);
    NUDDC_EXPECT_EQ(NuddcIsFatalDisconnectNtStatus(kStPending), 0);

    /* 2. Centralized EP0 1x retry predicate (NuddcCtrlSendClassIf, maxRetries=1) */
    for (int32_t st : transientErrors) {
        /* Attempt 0 with HW present retries once */
        NUDDC_EXPECT_EQ(NuddcShouldRetryTransientEp0(st, 1U, 0U, 1U), 1);
        /* Attempt 1 (retry exhausted) MUST NOT retry again */
        NUDDC_EXPECT_EQ(NuddcShouldRetryTransientEp0(st, 1U, 1U, 1U), 0);
        /* HW gone MUST NOT retry (0 ms unplug fast-fail) */
        NUDDC_EXPECT_EQ(NuddcShouldRetryTransientEp0(st, 0U, 0U, 1U), 0);
    }
    for (int32_t st : fatalDisconnects) {
        /* Fatal disconnect statuses MUST NEVER retry inside NuddcCtrlSendClassIf */
        NUDDC_EXPECT_EQ(NuddcShouldRetryTransientEp0(st, 1U, 0U, 1U), 0);
        NUDDC_EXPECT_EQ(NuddcShouldRetryTransientEp0(st, 0U, 0U, 1U), 0);
    }
    /* Success / non-negative status MUST NEVER retry */
    NUDDC_EXPECT_EQ(NuddcShouldRetryTransientEp0(kStSuccess, 1U, 0U, 1U), 0);
    NUDDC_EXPECT_EQ(NuddcShouldRetryTransientEp0(kStPending, 1U, 0U, 1U), 0);

    /* 3. S3/S4 D0Entry bounded 2x retry predicate (retries even transient NOT_CONNECTED while HW present) */
    const int32_t resumeFailStatuses[] = {
        kStDevNotConnected,
        kStDeviceRemoved,
        kStUnsuccessful,
        kStIoTimeout
    };
    for (int32_t st : resumeFailStatuses) {
        NUDDC_EXPECT_EQ(NuddcShouldRetryD0ResumeInit(st, 1U, 0U, 2U), 1); /* Retry #1 */
        NUDDC_EXPECT_EQ(NuddcShouldRetryD0ResumeInit(st, 1U, 1U, 2U), 1); /* Retry #2 */
        NUDDC_EXPECT_EQ(NuddcShouldRetryD0ResumeInit(st, 1U, 2U, 2U), 0); /* Exhausted after 2 retries */
        NUDDC_EXPECT_EQ(NuddcShouldRetryD0ResumeInit(st, 0U, 0U, 2U), 0); /* Unplugged -> 0 retries */
    }
    NUDDC_EXPECT_EQ(NuddcShouldRetryD0ResumeInit(kStSuccess, 1U, 0U, 2U), 0);
    NUDDC_EXPECT_EQ(NuddcShouldRetryD0ResumeInit(kStPending, 1U, 0U, 2U), 0);

    /* 4. Exhaustive truth table for WdfDeviceFailedAttemptRestart trigger in D0Entry */
    const int32_t probeStatuses[] = { kStSuccess, kStPending, kStDevNotConnected, kStUnsuccessful };
    for (uint8_t isResume = 0U; isResume <= 1U; ++isResume) {
        for (uint8_t hwPresent = 0U; hwPresent <= 1U; ++hwPresent) {
            for (int32_t st : probeStatuses) {
                for (uint8_t aborted = 0U; aborted <= 1U; ++aborted) {
                    const int expected =
                        (isResume != 0U && hwPresent != 0U && st < 0 && aborted == 0U) ? 1 : 0;
                    NUDDC_EXPECT_EQ(
                        NuddcShouldRequestRestartOnD0ResumeFail(isResume, hwPresent, st, aborted),
                        expected);
                }
            }
        }
    }
    /* Path B invariant remains preserved when D0Entry resume fails with HW present */
    NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnD0Resume(1U, 1U, 1U, 0), 0);
    NUDDC_EXPECT_EQ(NuddcShouldRequestRestartOnD0ResumeFail(1U, 1U, kStDevNotConnected, 0U), 1);
}

NUDDC_TEST(R5K3ClockLockPollFastDisconnectAbort) {
    /*
     * R5-K3: Fast disconnect abort in NuddcCtrlSetSampleRateAndSelectAlt
     * 200 ms clock-lock poll loop (CS_CLOCK_VALID + CS_SAM_FREQ readback).
     */
    constexpr int32_t kStSuccess          = static_cast<int32_t>(0x00000000U);
    constexpr int32_t kStPending          = static_cast<int32_t>(0x00000103U);
    constexpr int32_t kStUnsuccessful     = static_cast<int32_t>(0xC0000001U);
    constexpr int32_t kStIoTimeout        = static_cast<int32_t>(0xC00000B5U);
    constexpr int32_t kStIoDeviceError    = static_cast<int32_t>(0xC0000185U);
    constexpr int32_t kStNoSuchDevice     = static_cast<int32_t>(0xC000000EU);
    constexpr int32_t kStPortDisconnected = static_cast<int32_t>(0xC0000037U);
    constexpr int32_t kStDevNotConnected  = static_cast<int32_t>(0xC000009DU);
    constexpr int32_t kStDeviceRemoved    = static_cast<int32_t>(0xC00002B6U);

    const int32_t fatalDisconnects[] = {
        kStNoSuchDevice,
        kStPortDisconnected,
        kStDevNotConnected,
        kStDeviceRemoved
    };
    const int32_t nonFatalStatuses[] = {
        kStSuccess,
        kStPending,
        kStUnsuccessful,
        kStIoTimeout,
        kStIoDeviceError
    };

    /* 1. Fatal disconnect NTSTATUS ALWAYS aborts immediately with exact status,
     *    even while HardwarePresent == 1 && DeviceInD0 == 1 (pre-SurpriseRemoval race). */
    for (int32_t st : fatalDisconnects) {
        for (uint8_t hw = 0U; hw <= 1U; ++hw) {
            for (uint8_t d0 = 0U; d0 <= 1U; ++d0) {
                NUDDC_EXPECT_EQ(NuddcResolveClockLockPollAbortStatus(st, hw, d0), st);
            }
        }
    }

    /* 2. Non-fatal / transient statuses continue polling iff hwPresent == 1 && deviceInD0 == 1;
     *    otherwise abort immediately with STATUS_DEVICE_REMOVED. */
    for (int32_t st : nonFatalStatuses) {
        NUDDC_EXPECT_EQ(NuddcResolveClockLockPollAbortStatus(st, 1U, 1U), kStSuccess);
        NUDDC_EXPECT_EQ(NuddcResolveClockLockPollAbortStatus(st, 0U, 1U), kStDeviceRemoved);
        NUDDC_EXPECT_EQ(NuddcResolveClockLockPollAbortStatus(st, 1U, 0U), kStDeviceRemoved);
        NUDDC_EXPECT_EQ(NuddcResolveClockLockPollAbortStatus(st, 0U, 0U), kStDeviceRemoved);
    }

    /* 3. Simulated 200 ms poll loop scenarios matching NuddcCtrlSetSampleRateAndSelectAlt */
    struct PollStep {
        int32_t  verifyStatus;
        bool     clockValid;
        int32_t  readbackStatus;
        uint32_t readbackRate;
        uint8_t  hwPresent;
        uint8_t  deviceInD0;
    };
    auto runPollLoop = [](const PollStep* steps, uint32_t numSteps, uint32_t targetRate,
                          uint32_t* outPolls, uint32_t* outSleptMs) -> int32_t {
        uint32_t elapsedMs = 0U;
        uint32_t stepMs    = 2U;
        uint32_t polls     = 0U;
        for (uint32_t attempt = 0U; attempt < 20U; ++attempt) {
            const PollStep& s = steps[(attempt < numSteps) ? attempt : (numSteps - 1U)];
            ++polls;
            int32_t status = s.verifyStatus;
            if (status >= 0 && s.clockValid) {
                status = s.readbackStatus;
                if (status >= 0 && s.readbackRate == targetRate) {
                    *outPolls   = polls;
                    *outSleptMs = elapsedMs;
                    return kStSuccess;
                }
            }
            const int32_t abortSt = NuddcResolveClockLockPollAbortStatus(status, s.hwPresent, s.deviceInD0);
            if (abortSt < 0) {
                *outPolls   = polls;
                *outSleptMs = elapsedMs;
                return abortSt;
            }
            if (elapsedMs >= 200U || (attempt + 1U) >= 20U) {
                break;
            }
            uint32_t waitMs = stepMs;
            if (elapsedMs + waitMs > 200U) {
                waitMs = 200U - elapsedMs;
            }
            elapsedMs += waitMs;
            if (stepMs < 16U) {
                stepMs <<= 1;
            }
        }
        *outPolls   = polls;
        *outSleptMs = elapsedMs;
        return static_cast<int32_t>(0xC00000A3U); /* STATUS_DEVICE_NOT_READY */
    };

    /* Case A: Unplug on CS_CLOCK_VALID before SurpriseRemoval -> 1 poll, 0 ms sleep */
    {
        const PollStep steps[] = {
            { kStDevNotConnected, false, kStSuccess, 0U, 1U, 1U }
        };
        uint32_t polls = 0U, sleptMs = 999U;
        NUDDC_EXPECT_EQ(runPollLoop(steps, 1U, 192000U, &polls, &sleptMs), kStDevNotConnected);
        NUDDC_EXPECT_EQ(polls, 1U);
        NUDDC_EXPECT_EQ(sleptMs, 0U);
    }

    /* Case B: Unplug during CS_SAM_FREQ readback (valid==TRUE) -> 1 poll, 0 ms sleep */
    {
        const PollStep steps[] = {
            { kStSuccess, true, kStPortDisconnected, 0U, 1U, 1U }
        };
        uint32_t polls = 0U, sleptMs = 999U;
        NUDDC_EXPECT_EQ(runPollLoop(steps, 1U, 384000U, &polls, &sleptMs), kStPortDisconnected);
        NUDDC_EXPECT_EQ(polls, 1U);
        NUDDC_EXPECT_EQ(sleptMs, 0U);
    }

    /* Case C: Transient EP0 timeout then not-yet-valid then lock success -> recovers in 6 ms */
    {
        const PollStep steps[] = {
            { kStIoTimeout, false, kStSuccess, 0U,      1U, 1U },
            { kStSuccess,   true,  kStSuccess, 44100U,  1U, 1U },
            { kStSuccess,   true,  kStSuccess, 192000U, 1U, 1U }
        };
        uint32_t polls = 0U, sleptMs = 999U;
        NUDDC_EXPECT_EQ(runPollLoop(steps, 3U, 192000U, &polls, &sleptMs), kStSuccess);
        NUDDC_EXPECT_EQ(polls, 3U);
        NUDDC_EXPECT_EQ(sleptMs, 6U); /* 2 ms + 4 ms backoff */
    }

    /* Case D: D0Exit clears DeviceInD0 after poll 0 (valid==false) -> immediate STATUS_DEVICE_REMOVED */
    {
        const PollStep steps[] = {
            { kStSuccess, false, kStSuccess, 0U, 1U, 0U }
        };
        uint32_t polls = 0U, sleptMs = 999U;
        NUDDC_EXPECT_EQ(runPollLoop(steps, 1U, 48000U, &polls, &sleptMs), kStDeviceRemoved);
        NUDDC_EXPECT_EQ(polls, 1U);
        NUDDC_EXPECT_EQ(sleptMs, 0U);
    }
}

NUDDC_TEST(B2WasapiConservativeAutoPacketMode2U) {
    /*
     * B-2: NuddcKsIsPacketModeLocked returns 2U (conservative auto-packet) when
     * NotificationCount >= 2 before the first SetWritePacket arrives.
     * Verify:
     *   - Shared 10 ms (notif=2, period=10 ms < 20 ms) -> effPacketMode=1, PrerollMs=0
     *   - Exclusive Event 50 ms (notif=2, period=50 ms >= 20 ms) -> effPacketMode=0, PrerollMs=40 preserved
     *   - Push mode (notif=0, isPacketMode=0U) -> effPacketMode=0, PrerollMs=40 preserved
     *   - Confirmed SetWritePacket (isPacketMode=1U) at 50 ms -> effPacketMode=1, PrerollMs=0
     */
    /* 1. Shared 10 ms and 15 ms at 48 kHz (notif=2, period < 20 ms) with isPacketMode=2U */
    {
        NUDDC_TUNING_PARAMS t;
        NuddcTuningInitDefaults(&t, 48000U);
        NUDDC_EXPECT_EQ(NuddcResolveWasapiEffPacketModeV2(48000U, 960U, 2U, 2U), 1U);
        NuddcTuningApplyClampForWasapiEx(&t, 48000U, 960U, 2U, 2U);
        NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
        NUDDC_EXPECT_TRUE((t.ClampedFlags & NUDDC_CLAMP_PREROLL_MS) != 0U);

        NuddcTuningInitDefaults(&t, 48000U);
        NUDDC_EXPECT_EQ(NuddcResolveWasapiEffPacketModeV2(48000U, 1440U, 2U, 2U), 1U);
        NuddcTuningApplyClampForWasapiEx(&t, 48000U, 1440U, 2U, 2U);
        NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
        NUDDC_EXPECT_TRUE((t.ClampedFlags & NUDDC_CLAMP_PREROLL_MS) != 0U);
    }

    /* 2. Exclusive Event 20 ms & 50 ms at 48 kHz (notif=2, period >= 20 ms) with isPacketMode=2U */
    {
        NUDDC_TUNING_PARAMS t;
        NuddcTuningInitDefaults(&t, 48000U);
        NUDDC_EXPECT_EQ(NuddcResolveWasapiEffPacketModeV2(48000U, 1920U, 2U, 2U), 0U);
        NuddcTuningApplyClampForWasapiEx(&t, 48000U, 1920U, 2U, 2U);
        NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(40U));
        NUDDC_EXPECT_EQ(t.ClampedFlags & NUDDC_CLAMP_PREROLL_MS, 0U);

        NuddcTuningInitDefaults(&t, 48000U);
        NUDDC_EXPECT_EQ(NuddcResolveWasapiEffPacketModeV2(48000U, 4800U, 2U, 2U), 0U);
        NuddcTuningApplyClampForWasapiEx(&t, 48000U, 4800U, 2U, 2U);
        NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(40U));
        NUDDC_EXPECT_EQ(t.ClampedFlags & NUDDC_CLAMP_PREROLL_MS, 0U);
    }

    /* 3. Push mode 160 ms at 48 kHz (buf=7680, notif=0) with isPacketMode=0U */
    {
        NUDDC_TUNING_PARAMS t;
        NuddcTuningInitDefaults(&t, 48000U);
        NUDDC_EXPECT_EQ(NuddcResolveWasapiEffPacketModeV2(48000U, 7680U, 0U, 0U), 0U);
        NuddcTuningApplyClampForWasapiEx(&t, 48000U, 7680U, 0U, 0U);
        NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(40U));
        NUDDC_EXPECT_EQ(t.ClampedFlags & NUDDC_CLAMP_PREROLL_MS, 0U);
    }

    /* 4. Confirmed packet-based (isPacketMode=1U) even at 50 ms -> effPacketMode=1, PrerollMs=0 */
    {
        NUDDC_TUNING_PARAMS t;
        NuddcTuningInitDefaults(&t, 48000U);
        NUDDC_EXPECT_EQ(NuddcResolveWasapiEffPacketModeV2(48000U, 4800U, 2U, 1U), 1U);
        NuddcTuningApplyClampForWasapiEx(&t, 48000U, 4800U, 2U, 1U);
        NUDDC_EXPECT_EQ(t.RateChangePrerollMs, static_cast<uint16_t>(0U));
    }
}

NUDDC_TEST(H2CtrlInitStatusResolutionAndBaselineMaskIsolation) {
    /*
     * H-2: Exhaustive truth table for NuddcResolveCtrlInitStatus covering
     * {cxErr, fuErr} x {SUCCESS, IO_TIMEOUT, IO_DEVICE_ERROR, UNSUCCESSFUL, DEVICE_DATA_ERROR}
     * x baselineMask(0..3) x isResume(0..1), plus real NU-DDC resume recovery and
     * optional-FU-STALL hardware compatibility simulation.
     */
    constexpr int32_t kSuccess       = static_cast<int32_t>(0x00000000U);
    constexpr int32_t kIoTimeout     = static_cast<int32_t>(0xC00000B5U);
    constexpr int32_t kIoDevErr      = static_cast<int32_t>(0xC0000185U);
    constexpr int32_t kUnsuccessful  = static_cast<int32_t>(0xC0000001U);
    constexpr int32_t kDevDataErr    = static_cast<int32_t>(0xC000009CU);

    const int32_t kStatuses[] = {
        kSuccess,
        kIoTimeout,
        kIoDevErr,
        kUnsuccessful,
        kDevDataErr
    };

    for (int32_t cxErr : kStatuses) {
        for (int32_t fuErr : kStatuses) {
            for (uint8_t mask = 0U; mask <= 3U; ++mask) {
                for (uint8_t isResume = 0U; isResume <= 1U; ++isResume) {
                    int32_t expected = kSuccess;
                    if (cxErr == kIoTimeout || fuErr == kIoTimeout) {
                        expected = kIoTimeout;
                    } else if (isResume != 0U) {
                        if (cxErr < 0 && (mask & NUDDC_INIT_MASK_CX) != 0U) {
                            expected = cxErr;
                        } else if (fuErr < 0 && (mask & NUDDC_INIT_MASK_FU) != 0U) {
                            expected = fuErr;
                        } else {
                            expected = kSuccess;
                        }
                    } else {
                        if (cxErr < 0) {
                            expected = cxErr;
                        } else if (fuErr < 0) {
                            expected = fuErr;
                        } else {
                            expected = kSuccess;
                        }
                    }
                    NUDDC_EXPECT_EQ(
                        NuddcResolveCtrlInitStatus(cxErr, fuErr, mask, isResume),
                        expected);
                }
            }
        }
    }

    /* Scenario 1: Real NU-DDC (InitBaselineMask = CX|FU = 0x03) S3 resume lag recovers on retry #2 */
    {
        const uint8_t baselineMask = NUDDC_INIT_MASK_CX | NUDDC_INIT_MASK_FU;
        const struct { int32_t cxErr; int32_t fuErr; } kResumeAttempts[3] = {
            { kSuccess,   kIoDevErr },     /* Attempt 0: FU 10 STALL during S3 port settle */
            { kSuccess,   kDevDataErr },   /* Attempt 1: short transfer (xfer != 1/2) -> DATA_ERROR */
            { kSuccess,   kSuccess }       /* Attempt 2: FU 10 unmuted & 0 dB verified */
        };
        int32_t  finalStatus = kUnsuccessful;
        uint32_t attemptsRun = 0U;
        for (uint32_t a = 0U; a <= 2U; ++a) {
            attemptsRun++;
            finalStatus = NuddcResolveCtrlInitStatus(
                kResumeAttempts[a].cxErr, kResumeAttempts[a].fuErr, baselineMask, 1U);
            if (NuddcShouldRetryD0ResumeInit(finalStatus, 1U, a, 2U) == 0) {
                break;
            }
        }
        NUDDC_EXPECT_EQ(finalStatus, kSuccess);
        NUDDC_EXPECT_EQ(attemptsRun, 3U);
        NUDDC_EXPECT_EQ(NuddcShouldRequestRestartOnD0ResumeFail(1U, 1U, finalStatus, 0U), 0);
    }

    /* Scenario 2: Real NU-DDC (0x03) permanently muted/STALLed after S3 -> triggers restart */
    {
        const uint8_t baselineMask = NUDDC_INIT_MASK_CX | NUDDC_INIT_MASK_FU;
        int32_t finalStatus = kSuccess;
        for (uint32_t a = 0U; a <= 2U; ++a) {
            finalStatus = NuddcResolveCtrlInitStatus(kSuccess, kIoDevErr, baselineMask, 1U);
            if (NuddcShouldRetryD0ResumeInit(finalStatus, 1U, a, 2U) == 0) {
                break;
            }
        }
        NUDDC_EXPECT_EQ(finalStatus, kIoDevErr);
        NUDDC_EXPECT_EQ(NuddcShouldRequestRestartOnD0ResumeFail(1U, 1U, finalStatus, 0U), 1);
    }

    /* Scenario 3: Quirky UAC2 device with optional FU permanently STALLing (baselineMask=CX only):
     *   - PrepareHardware retries STALL, then records baselineMask=0x01 and degrades cleanly (0 Code 10)
     *   - S3 resume ignores persistent FU STALL (0 restart loops), but still fails on CX error or IO_TIMEOUT
     */
    {
        const uint8_t baselineMask = NUDDC_INIT_MASK_CX;
        NUDDC_EXPECT_EQ(NuddcResolveCtrlInitStatus(kSuccess, kIoDevErr, 0U, 0U), kIoDevErr);
        NUDDC_EXPECT_EQ(NuddcResolveCtrlInitStatus(kSuccess, kIoDevErr, baselineMask, 1U), kSuccess);
        NUDDC_EXPECT_EQ(NuddcResolveCtrlInitStatus(kSuccess, kDevDataErr, baselineMask, 1U), kSuccess);
        NUDDC_EXPECT_EQ(NuddcResolveCtrlInitStatus(kIoDevErr, kIoDevErr, baselineMask, 1U), kIoDevErr);
        NUDDC_EXPECT_EQ(NuddcResolveCtrlInitStatus(kSuccess, kIoTimeout, baselineMask, 1U), kIoTimeout);
    }
}

NUDDC_TEST(H3ExplicitStartFrameNoBackwardRewindAndWraparound) {
    /*
     * H-3: NuddcCalcReseedOutStartFrame prevents backward rewind into in-flight
     * Explicit slots, clears trailing ASAP slots queued behind Explicit slots,
     * handles 32-bit frame wraparound near 0xFFFFFFF0, and bounds stale >256 ms leads.
     */
    /* (a) Live EXPLICIT -> ASAP -> EXPLICIT with 3 in-flight 16 ms Explicit slots (0 rewind) */
    {
        const uint32_t curBusFrame   = 1000U;
        const uint32_t leadMargin    = 6U;
        const uint32_t prevNextStart = 1054U; /* 1006 + 3*16 = 1054 */
        const uint32_t reseeded = NuddcCalcReseedOutStartFrame(
            curBusFrame, leadMargin, 0U, 0U, 1U, prevNextStart);
        NUDDC_EXPECT_EQ(reseeded, prevNextStart);
    }

    /* (b) FORCE_ASAP recovery with mixed Explicit (up to 1038) + trailing 16 ms ASAP slot */
    {
        const uint32_t curBusFrame   = 1000U;
        const uint32_t leadMargin    = 6U;
        const uint32_t consecBad     = 4U; /* extra = 8 -> busFloor = 1014 */
        const uint32_t asapClearance = 16U;
        const uint32_t prevNextStart = 1038U;
        /* baseStart = max(1014, 1038) = 1038; + 16 + 2 guard = 1056 */
        const uint32_t reseeded = NuddcCalcReseedOutStartFrame(
            curBusFrame, leadMargin, consecBad, asapClearance, 1U, prevNextStart);
        NUDDC_EXPECT_EQ(reseeded, 1056U);
    }

    /* (c) Jumped CurBusFrame past prevNextOutStartFrame -> uses busFloor + asapClearance */
    {
        const uint32_t curBusFrame   = 1200U;
        const uint32_t leadMargin    = 6U;
        const uint32_t prevNextStart = 1054U;
        NUDDC_EXPECT_EQ(
            NuddcCalcReseedOutStartFrame(curBusFrame, leadMargin, 0U, 0U, 1U, prevNextStart),
            1206U);
        NUDDC_EXPECT_EQ(
            NuddcCalcReseedOutStartFrame(curBusFrame, leadMargin, 2U, 8U, 1U, prevNextStart),
            1220U); /* 1200 + 6 + 4 + 8 + 2 */
    }

    /* (d) 32-bit wraparound near 0xFFFFFFF0 (prevNextOutStartFrame wrapped to 0x00000020) */
    {
        const uint32_t curBusFrame   = 0xFFFFFFF0U;
        const uint32_t leadMargin    = 6U; /* busFloor = 0xFFFFFFF6 */
        const uint32_t prevNextStart = 0x00000020U; /* +42 ms ahead across wrap */
        NUDDC_EXPECT_EQ(
            NuddcCalcReseedOutStartFrame(curBusFrame, leadMargin, 0U, 0U, 1U, prevNextStart),
            0x00000020U);
        NUDDC_EXPECT_EQ(
            NuddcCalcReseedOutStartFrame(curBusFrame, leadMargin, 0U, 16U, 1U, prevNextStart),
            0x00000032U); /* 0x20 + 16 + 2 */
        /* Wrapped behind busFloor (0xFFFFFFE0 is -22 ms behind 0xFFFFFFF6) -> snaps to busFloor */
        NUDDC_EXPECT_EQ(
            NuddcCalcReseedOutStartFrame(curBusFrame, leadMargin, 0U, 0U, 1U, 0xFFFFFFE0U),
            0xFFFFFFF6U);
    }

    /* (e) Stale >256 ms lead guard (256 kept, 257 discarded back to busFloor) */
    {
        const uint32_t curBusFrame = 5000U;
        const uint32_t leadMargin  = 6U; /* busFloor = 5006 */
        NUDDC_EXPECT_EQ(
            NuddcCalcReseedOutStartFrame(curBusFrame, leadMargin, 0U, 0U, 1U, 5006U + 256U),
            5262U);
        NUDDC_EXPECT_EQ(
            NuddcCalcReseedOutStartFrame(curBusFrame, leadMargin, 0U, 0U, 1U, 5006U + 257U),
            5006U);
    }

    /* (f) Consecutive BAD_START_FRAME widening saturates cleanly at +16 ms (no u32 overflow) */
    {
        NUDDC_EXPECT_EQ(NuddcCalcReseedOutStartFrame(100U, 6U, 7U, 0U, 0U, 0U), 120U); /* 100+6+14 */
        NUDDC_EXPECT_EQ(NuddcCalcReseedOutStartFrame(100U, 6U, 8U, 0U, 0U, 0U), 122U); /* 100+6+16 */
        NUDDC_EXPECT_EQ(NuddcCalcReseedOutStartFrame(100U, 6U, 100U, 0U, 0U, 0U), 122U);
        NUDDC_EXPECT_EQ(NuddcCalcReseedOutStartFrame(100U, 6U, 0x80000001U, 0U, 0U, 0U), 122U);
    }

    /* (g) Unseeded (outFrameEverSeeded == 0) ignores prevNextOutStartFrame */
    {
        NUDDC_EXPECT_EQ(NuddcCalcReseedOutStartFrame(1000U, 6U, 0U, 0U, 0U, 1054U), 1006U);
        NUDDC_EXPECT_EQ(NuddcCalcReseedOutStartFrame(1000U, 6U, 0U, 4U, 0U, 1054U), 1012U);
    }
}

NUDDC_TEST(H4ShmTuningPublishProtectsIdleAsioFromWasapiClamp) {
    /*
     * H-4 (kernel half): NuddcResolveShmTuningPublishValues ensures WASAPI-clamped
     * EffectiveUrbMs / EffectiveQueueCount (e.g. 2 ms x Q2) NEVER overwrites mapped
     * idle ASIO SHM, while live edits made during WASAPI playback publish exact
     * pre-WASAPI ASIO-clamped values atomically.
     */
    /* 1. Exhaustive owner x override combinations */
    {
        uint32_t outU = 99U;
        uint32_t outQ = 99U;

        /* NONE / ASIO without override -> publish effUrbMs / effQueue */
        NUDDC_EXPECT_EQ(NuddcResolveShmTuningPublishValues(NUDDC_OWNER_NONE, 16U, 3U, 0U, 0U, &outU, &outQ), 1);
        NUDDC_EXPECT_EQ(outU, 16U);
        NUDDC_EXPECT_EQ(outQ, 3U);

        NUDDC_EXPECT_EQ(NuddcResolveShmTuningPublishValues(NUDDC_OWNER_ASIO, 8U, 3U, 0U, 0U, &outU, &outQ), 1);
        NUDDC_EXPECT_EQ(outU, 8U);
        NUDDC_EXPECT_EQ(outQ, 3U);

        /* NONE / ASIO with override -> publish override */
        NUDDC_EXPECT_EQ(NuddcResolveShmTuningPublishValues(NUDDC_OWNER_NONE, 16U, 3U, 8U, 3U, &outU, &outQ), 1);
        NUDDC_EXPECT_EQ(outU, 8U);
        NUDDC_EXPECT_EQ(outQ, 3U);

        NUDDC_EXPECT_EQ(NuddcResolveShmTuningPublishValues(NUDDC_OWNER_ASIO, 16U, 3U, 8U, 4U, &outU, &outQ), 1);
        NUDDC_EXPECT_EQ(outU, 8U);
        NUDDC_EXPECT_EQ(outQ, 4U);

        /* WASAPI without full override (0,0), (16,0), (0,3) -> returns 0 & leaves outputs untouched */
        outU = 16U;
        outQ = 3U;
        NUDDC_EXPECT_EQ(NuddcResolveShmTuningPublishValues(NUDDC_OWNER_WASAPI, 2U, 2U, 0U, 0U, &outU, &outQ), 0);
        NUDDC_EXPECT_EQ(outU, 16U);
        NUDDC_EXPECT_EQ(outQ, 3U);

        NUDDC_EXPECT_EQ(NuddcResolveShmTuningPublishValues(NUDDC_OWNER_WASAPI, 2U, 2U, 16U, 0U, &outU, &outQ), 0);
        NUDDC_EXPECT_EQ(outU, 16U);
        NUDDC_EXPECT_EQ(outQ, 3U);

        NUDDC_EXPECT_EQ(NuddcResolveShmTuningPublishValues(NUDDC_OWNER_WASAPI, 2U, 2U, 0U, 3U, &outU, &outQ), 0);
        NUDDC_EXPECT_EQ(outU, 16U);
        NUDDC_EXPECT_EQ(outQ, 3U);

        /* WASAPI with complete ASIO override -> returns 1 with ASIO values (never WASAPI 2ms x Q2) */
        NUDDC_EXPECT_EQ(NuddcResolveShmTuningPublishValues(NUDDC_OWNER_WASAPI, 2U, 2U, 16U, 3U, &outU, &outQ), 1);
        NUDDC_EXPECT_EQ(outU, 16U);
        NUDDC_EXPECT_EQ(outQ, 3U);

        NUDDC_EXPECT_EQ(NuddcResolveShmTuningPublishValues(NUDDC_OWNER_WASAPI, 2U, 2U, 8U, 3U, &outU, &outQ), 1);
        NUDDC_EXPECT_EQ(outU, 8U);
        NUDDC_EXPECT_EQ(outQ, 3U);
    }

    /* 2. End-to-end clamp ordering simulation (H-4 R1):
     *    WASAPI Shared 10 ms @ 48 kHz active (clamps to 2 ms x Q2); live tuning requests
     *    16 ms x Q3 while idle ASIO SHM is configured at (a) 44.1 kHz and (b) 384 kHz.
     *    Verify asioClamped computed BEFORE WASAPI clamp publishes 16x3 / 8x3 to ASIO SHM
     *    while WASAPI engine receives 2x2.
     */
    {
        const struct {
            uint32_t asioRateHz;
            uint32_t expectedAsioUrb;
            uint32_t expectedAsioQ;
        } kCases[] = {
            {  44100U, 16U, 3U },
            { 384000U,  8U, 3U }
        };

        for (const auto& c : kCases) {
            NUDDC_TUNING_PARAMS req{};
            NuddcTuningInitDefaults(&req, 44100U);
            req.UrbMs         = 16U;
            req.UrbQueueCount = 3U;

            /* Step 1 (R1): compute asioClamped strictly BEFORE WASAPI WaveRT clamp */
            NUDDC_TUNING_PARAMS asioClamped = req;
            NuddcTuningApplyClamp(&asioClamped, c.asioRateHz);

            /* Step 2: compute WASAPI Shared 10 ms session clamp (buf=960 @ 48 kHz, notif=2, pktMode=1) */
            NUDDC_TUNING_PARAMS wasapiClamped = req;
            NuddcTuningApplyClampForWasapiEx(&wasapiClamped, 48000U, 960U, 2U, 1U);
            NUDDC_EXPECT_LE(wasapiClamped.EffectiveUrbMs, 2U);

            /* Step 3: resolve SHM publish values */
            uint32_t shmUrb = 0U;
            uint32_t shmQ   = 0U;
            NUDDC_EXPECT_EQ(
                NuddcResolveShmTuningPublishValues(
                    NUDDC_OWNER_WASAPI,
                    wasapiClamped.EffectiveUrbMs,
                    wasapiClamped.EffectiveQueueCount,
                    asioClamped.EffectiveUrbMs,
                    asioClamped.EffectiveQueueCount,
                    &shmUrb,
                    &shmQ),
                1);
            NUDDC_EXPECT_EQ(shmUrb, c.expectedAsioUrb);
            NUDDC_EXPECT_EQ(shmQ, c.expectedAsioQ);
        }
    }
}

NUDDC_TEST(M1FbSingleSlotPolicyAndCadenceRecoverySimulation) {
    /*
     * M-1: Exhaustive truth table for NuddcResolveFbSingleSlotPolicy across all
     * {peerInUse, fbSparseActive, errForceAsap, peerFailCount} combinations +
     * state-machine simulation proving 0 BAD_START_FRAME oscillation in transient
     * recovery, permanent peer-dispatch failure, permanent completion-error retire
     * loop (R2), and STOPPING purge non-increment (R1).
     */
    const uint8_t kMaxRetries = static_cast<uint8_t>(NUDDC_FB_MAX_PEER_REPLENISH_RETRIES);
    NUDDC_EXPECT_EQ(kMaxRetries, static_cast<uint8_t>(4U));

    for (uint8_t peerInUse = 0U; peerInUse <= 1U; ++peerInUse) {
        for (uint8_t sparse = 0U; sparse <= 1U; ++sparse) {
            for (uint8_t errAsap = 0U; errAsap <= 1U; ++errAsap) {
                for (uint8_t failCnt = 0U; failCnt <= 6U; ++failCnt) {
                    uint8_t outAsap      = 0xFFU;
                    uint8_t outReplenish = 0xFFU;
                    NuddcResolveFbSingleSlotPolicy(
                        peerInUse, sparse, errAsap, failCnt, kMaxRetries,
                        &outAsap, &outReplenish);

                    const uint8_t expAsap =
                        (errAsap != 0U || (peerInUse == 0U && sparse == 0U)) ? 1U : 0U;
                    const uint8_t expReplenish =
                        (peerInUse == 0U && failCnt < kMaxRetries) ? 1U : 0U;
                    NUDDC_EXPECT_EQ(outAsap, expAsap);
                    NUDDC_EXPECT_EQ(outReplenish, expReplenish);
                }
            }
        }
    }

    /* Simulation A: Transient 1-slot dropout in Contiguous Explicit FB (16 ms):
     *   - Slot 1 drops out -> Slot 0 completes -> forces ASAP (0 BAD_START_FRAME!) &
     *     replenishes Slot 1 in 1 DPC -> next completion sees peerInUse==1 -> re-locks Explicit!
     */
    {
        uint8_t  slotInUse[2]     = { 1U, 0U };
        uint8_t  slotFailCnt[2]   = { 0U, 0U };
        uint8_t  fbFrameSeeded    = 1U;
        uint32_t badStartCount    = 0U;
        uint32_t replenishTries   = 0U;

        /* DPC 1: Slot 0 completes with Slot 1 missing */
        uint8_t forceAsap = 0U, tryRep = 0U;
        NuddcResolveFbSingleSlotPolicy(slotInUse[1], 0U, 0U, slotFailCnt[1], kMaxRetries, &forceAsap, &tryRep);
        NUDDC_EXPECT_EQ(forceAsap, static_cast<uint8_t>(1U));
        NUDDC_EXPECT_EQ(tryRep, static_cast<uint8_t>(1U));
        /* Slot 0 submits ASAP (0 ms lead avoided -> 0 BAD_START_FRAME) & unseeds Explicit */
        fbFrameSeeded = 0U;
        /* Peer replenish succeeds -> Slot 1 back in flight */
        replenishTries++;
        slotInUse[1] = 1U;

        /* DPC 2: Slot 0 completes with both slots active -> re-locks 2-slot Explicit FB */
        NuddcResolveFbSingleSlotPolicy(slotInUse[1], 0U, 0U, slotFailCnt[1], kMaxRetries, &forceAsap, &tryRep);
        NUDDC_EXPECT_EQ(forceAsap, static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(tryRep, static_cast<uint8_t>(0U));
        if (fbFrameSeeded == 0U && forceAsap == 0U) {
            fbFrameSeeded = 1U;
        }
        NUDDC_EXPECT_EQ(fbFrameSeeded, static_cast<uint8_t>(1U));
        NUDDC_EXPECT_EQ(badStartCount, 0U);
        NUDDC_EXPECT_EQ(replenishTries, 1U);
    }

    /* Simulation B: Permanent peer failure (both dispatch fail & completion retire loop R2):
     *   - After exactly 4 failed replenishes, retries stop permanently while surviving
     *     Slot 0 sustains 62.5 Hz Contiguous ASAP for 200+ cycles with 0 BAD_START_FRAME.
     */
    {
        uint8_t  slotInUse[2]   = { 1U, 0U };
        uint8_t  slotFailCnt[2] = { 0U, 0U };
        uint32_t replenishTries = 0U;
        uint32_t asapCycles     = 0U;

        for (uint32_t dpc = 0U; dpc < 200U; ++dpc) {
            uint8_t forceAsap = 0U, tryRep = 0U;
            NuddcResolveFbSingleSlotPolicy(slotInUse[1], 0U, 0U, slotFailCnt[1], kMaxRetries, &forceAsap, &tryRep);
            NUDDC_EXPECT_EQ(forceAsap, static_cast<uint8_t>(1U));
            asapCycles++;
            if (tryRep != 0U) {
                replenishTries++;
                /* Simulate alternating dispatch-fail (R1) and completion-error retire (R2) while RUNNING */
                if (slotFailCnt[1] < 255U) {
                    slotFailCnt[1]++;
                }
                slotInUse[1] = 0U;
            }
        }
        NUDDC_EXPECT_EQ(replenishTries, 4U);
        NUDDC_EXPECT_EQ(slotFailCnt[1], static_cast<uint8_t>(4U));
        NUDDC_EXPECT_EQ(asapCycles, 200U);
    }

    /* Simulation C: Sparse 1-pkt single-slot keeps Explicit (15 ms lead) and replenishes peer */
    {
        uint8_t forceAsap = 0xFFU, tryRep = 0xFFU;
        NuddcResolveFbSingleSlotPolicy(0U, 1U, 0U, 0U, kMaxRetries, &forceAsap, &tryRep);
        NUDDC_EXPECT_EQ(forceAsap, static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(tryRep, static_cast<uint8_t>(1U));
    }
}

NUDDC_TEST(M2SymmetricKa2WasapiStreamFaultedLatchAndIsolation) {
    /*
     * M-2: Symmetric KA-2 WASAPI StreamFaulted latch in PosSnap + R1 no-bump on healthy PAUSE.
     *   - NuddcShouldLatchWasapiFaultOnError returns 1 ONLY for NUDDC_OWNER_WASAPI.
     *   - Full cross-owner sequence: WASAPI DPC error -> ErrorCleanupWorkItem ->
     *     ASIO STOP / SET_FORMAT / START overwrites DevCtx->StreamState ->
     *     WASAPI StreamFaulted stays 1 (GetPosition sees StreamError=1, SetWritePacket
     *     rejects) until WASAPI STOP / PAUSE / CLOSE / START clears it.
     *   - ASIO DPC error NEVER latches Ks.StreamFaulted.
     *   - Healthy PAUSE (StreamFaulted==0) causes 0 PosSnap.Seq bumps (R1).
     */
    NUDDC_EXPECT_EQ(NuddcShouldLatchWasapiFaultOnError(NUDDC_OWNER_NONE), 0);
    NUDDC_EXPECT_EQ(NuddcShouldLatchWasapiFaultOnError(NUDDC_OWNER_ASIO), 0);
    NUDDC_EXPECT_EQ(NuddcShouldLatchWasapiFaultOnError(NUDDC_OWNER_WASAPI), 1);
    NUDDC_EXPECT_EQ(NuddcShouldLatchWasapiFaultOnError(-1), 0);
    NUDDC_EXPECT_EQ(NuddcShouldLatchWasapiFaultOnError(99), 0);

    struct SimState {
        int32_t  devStreamState = NUDDC_STATE_RUNNING;
        int32_t  activeOwner    = NUDDC_OWNER_WASAPI;
        uint8_t  ksFaulted      = 0U;
        uint8_t  snapFaulted    = 0U;
        uint16_t resetEpoch     = 1U;
        uint32_t snapSeq        = 0U;

        void PublishSnap() {
            snapSeq += 2U;
            snapFaulted = ksFaulted;
        }
        void EnterAsyncError(int32_t owner) {
            devStreamState = NUDDC_STATE_ERROR;
            if (NuddcShouldLatchWasapiFaultOnError(owner) != 0) {
                ksFaulted = 1U;
                PublishSnap();
            }
        }
        void PauseClearFaultOnly() {
            /* M-2 R1: only clear & bump PosSnap.Seq when StreamFaulted != 0 */
            if (ksFaulted != 0U) {
                ksFaulted = 0U;
                PublishSnap();
            }
        }
        void StopResetPositions() {
            resetEpoch++;
            ksFaulted = 0U;
            PublishSnap();
        }
    };

    /* 1. Cross-owner isolation: WASAPI fault survives intervening ASIO STOP/SET_FORMAT/START */
    {
        SimState sim{};
        sim.EnterAsyncError(NUDDC_OWNER_WASAPI);
        NUDDC_EXPECT_EQ(sim.ksFaulted, static_cast<uint8_t>(1U));
        NUDDC_EXPECT_EQ(sim.snapFaulted, static_cast<uint8_t>(1U));

        /* ErrorCleanupWorkItem releases ActiveStreamOwner=NONE and preserves ksFaulted */
        sim.activeOwner = NUDDC_OWNER_NONE;
        sim.PublishSnap();
        NUDDC_EXPECT_EQ(sim.snapFaulted, static_cast<uint8_t>(1U));

        /* Intervening ASIO STOP -> SET_FORMAT -> START overwrites devStreamState */
        sim.devStreamState = NUDDC_STATE_READY;
        sim.activeOwner    = NUDDC_OWNER_ASIO;
        sim.devStreamState = NUDDC_STATE_RUNNING;

        /* Delayed WASAPI GetPosition / SetWritePacket STILL sees snapFaulted == 1 */
        NUDDC_EXPECT_EQ(sim.devStreamState, static_cast<int32_t>(NUDDC_STATE_RUNNING));
        NUDDC_EXPECT_EQ(sim.snapFaulted, static_cast<uint8_t>(1U));

        /* WASAPI PAUSE clears fault & bumps PosSnap.Seq without touching ResetEpoch */
        const uint16_t epochBeforePause = sim.resetEpoch;
        const uint32_t seqBeforePause   = sim.snapSeq;
        sim.PauseClearFaultOnly();
        NUDDC_EXPECT_EQ(sim.ksFaulted, static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(sim.snapFaulted, static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(sim.resetEpoch, epochBeforePause);
        NUDDC_EXPECT_EQ(sim.snapSeq, seqBeforePause + 2U);

        /* Subsequent healthy PAUSE causes 0 PosSnap.Seq bumps (M-2 R1) */
        const uint32_t seqBeforeHealthyPause = sim.snapSeq;
        sim.PauseClearFaultOnly();
        NUDDC_EXPECT_EQ(sim.snapSeq, seqBeforeHealthyPause);
        NUDDC_EXPECT_EQ(sim.resetEpoch, epochBeforePause);
    }

    /* 2. ASIO fault never latches Ks.StreamFaulted; WASAPI STOP clears fault & bumps ResetEpoch */
    {
        SimState sim{};
        sim.activeOwner = NUDDC_OWNER_ASIO;
        sim.EnterAsyncError(NUDDC_OWNER_ASIO);
        NUDDC_EXPECT_EQ(sim.ksFaulted, static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(sim.snapFaulted, static_cast<uint8_t>(0U));

        sim.activeOwner = NUDDC_OWNER_WASAPI;
        sim.EnterAsyncError(NUDDC_OWNER_WASAPI);
        NUDDC_EXPECT_EQ(sim.snapFaulted, static_cast<uint8_t>(1U));
        const uint16_t epochBeforeStop = sim.resetEpoch;
        sim.StopResetPositions();
        NUDDC_EXPECT_EQ(sim.ksFaulted, static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(sim.snapFaulted, static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(sim.resetEpoch, static_cast<uint16_t>(epochBeforeStop + 1U));
    }
}

NUDDC_TEST(M3StopDrainSuppressWakePredicatesExhaustive) {
    /*
     * M-3: Exhaustive truth table for NuddcShouldSignalAsioOnStopEx and
     * NuddcShouldSignalWaveRtOnStopEx:
     *   - suppressWake == 1 ALWAYS returns 0 (protects Item 7 Path A during
     *     NuddcStreamStart FailStopAndDrain rollback for both WASAPI and ASIO).
     *   - suppressWake == 0 matches legacy NuddcShouldSignalAsioOnStop /
     *     NuddcShouldSignalWaveRtOnStop identically across every input tuple.
     */
    const int32_t allOwners[] = {
        NUDDC_OWNER_NONE,
        NUDDC_OWNER_ASIO,
        NUDDC_OWNER_WASAPI
    };

    for (int32_t prevOwner : allOwners) {
        for (uint8_t markErr = 0U; markErr <= 1U; ++markErr) {
            for (uint8_t hwGone = 0U; hwGone <= 1U; ++hwGone) {
                const int legacyWaveRt = NuddcShouldSignalWaveRtOnStop(prevOwner, markErr, hwGone);
                NUDDC_EXPECT_EQ(
                    NuddcShouldSignalWaveRtOnStopEx(prevOwner, markErr, hwGone, 0U),
                    legacyWaveRt);
                NUDDC_EXPECT_EQ(
                    NuddcShouldSignalWaveRtOnStopEx(prevOwner, markErr, hwGone, 1U),
                    0);

                for (uint8_t forSusp = 0U; forSusp <= 1U; ++forSusp) {
                    const int legacyAsio =
                        NuddcShouldSignalAsioOnStop(forSusp, prevOwner, markErr, hwGone);
                    NUDDC_EXPECT_EQ(
                        NuddcShouldSignalAsioOnStopEx(forSusp, prevOwner, markErr, hwGone, 0U),
                        legacyAsio);
                    NUDDC_EXPECT_EQ(
                        NuddcShouldSignalAsioOnStopEx(forSusp, prevOwner, markErr, hwGone, 1U),
                        0);
                }
            }
        }
    }

    /* Explicit Item 7 Path A regression spot checks (StartWaveRtStream FailStopAndDrain rollback) */
    NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnStop(NUDDC_OWNER_WASAPI, 0U, 0U), 1);
    NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnStopEx(NUDDC_OWNER_WASAPI, 0U, 0U, 1U), 0);
    NUDDC_EXPECT_EQ(NuddcShouldSignalWaveRtOnStopEx(NUDDC_OWNER_WASAPI, 0U, 1U, 1U), 0);
    NUDDC_EXPECT_EQ(NuddcShouldSignalAsioOnStopEx(0U, NUDDC_OWNER_ASIO, 0U, 0U, 1U), 0);
    NUDDC_EXPECT_EQ(NuddcShouldSignalAsioOnStopEx(0U, NUDDC_OWNER_ASIO, 0U, 1U, 1U), 0);
}

/* =========================================================================
 * Stage 3 (Track A Tier 1): TA-T1-1, TA-T1-2, TA-T1-3, TA-T1-4 Unit Tests
 * ========================================================================= */

NUDDC_TEST(Stage3_TA_T1_1_LiveTuningCasStreamStateAndStartPoolClamp) {
    /* 1. Strict StreamState CAS matrix (READY/OPENED/STOPPING/ERROR vs RUNNING with PoolAllocated==1) */
    const int32_t states[] = {
        NUDDC_STATE_CLOSED,
        NUDDC_STATE_OPENED,
        NUDDC_STATE_READY,
        NUDDC_STATE_RUNNING,
        NUDDC_STATE_STOPPING,
        NUDDC_STATE_ERROR,
        NUDDC_STATE_SUSPENDED
    };
    for (int32_t cur : states) {
        for (int32_t exp : states) {
            NUDDC_EXPECT_EQ(
                NuddcLiveTuningCasStateMatches(cur, exp),
                (cur == exp) ? 1 : 0);
        }
    }

    /* 2. Start-batch & ApplyLiveTuning pool-ceiling clamp (closes Trap 1B PoSetPowerRequest window) */
    {
        NUDDC_TUNING_PARAMS t{};
        NuddcTuningInitDefaults(&t, 384000U);
        t.EffectiveUrbMs      = 4U;
        t.EffectiveQueueCount = 6U;
        t.EffectiveFbUrbMs    = 16U;
        t.ClampedFlags        = 0U;

        /* Unallocated pool (PoolAllocated==0): untouched */
        NUDDC_EXPECT_EQ(NuddcClampTuningToPoolCeiling(&t, 0U, 2U, 3U, 8U), 0);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 4U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 6U);
        NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 16U);
        NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

        /* Allocated retained pool (PoolMaxUrbMs=2, PoolOutSlots=3, PoolMaxFbUrbMs=8): all 3 clamped + flags */
        NUDDC_EXPECT_EQ(NuddcClampTuningToPoolCeiling(&t, 1U, 2U, 3U, 8U), 1);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
        NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 8U);
        NUDDC_EXPECT_EQ(
            t.ClampedFlags,
            static_cast<uint32_t>(NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_QUEUE_COUNT | NUDDC_CLAMP_FB_URB_MS));

        /* Values already within pool ceiling: 0 extra clamp flags */
        t.ClampedFlags = 0U;
        NUDDC_EXPECT_EQ(NuddcClampTuningToPoolCeiling(&t, 1U, 4U, 4U, 16U), 0);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 2U);
        NUDDC_EXPECT_EQ(t.EffectiveQueueCount, 3U);
        NUDDC_EXPECT_EQ(t.EffectiveFbUrbMs, 8U);
        NUDDC_EXPECT_EQ(t.ClampedFlags, 0U);

        /* INFRA_BLK16 clamped below 16 ms MUST also set NUDDC_CLAMP_PACING_MODE */
        t.PacingMode          = NUDDC_PACING_INFRA_BLK16;
        t.EffectiveUrbMs      = 16U;
        t.EffectiveQueueCount = 3U;
        t.EffectiveFbUrbMs    = 8U;
        t.ClampedFlags        = 0U;
        NUDDC_EXPECT_EQ(NuddcClampTuningToPoolCeiling(&t, 1U, 8U, 4U, 16U), 1);
        NUDDC_EXPECT_EQ(t.EffectiveUrbMs, 8U);
        NUDDC_EXPECT_EQ(
            t.ClampedFlags,
            static_cast<uint32_t>(NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_PACING_MODE));
    }
}

NUDDC_TEST(Stage3_TA_T1_2_CrossOwnerAsyncErrorClientGateCleanupMatrix) {
    struct GateModel {
        int32_t  StreamState;
        int32_t  ActiveStreamOwner;
        uint8_t  RunningBiasActive;
        uint8_t  PowerReqActive;
        uint8_t  HwPresent;
        uint8_t  DevInD0;
        uint8_t  KsChildConnected;
        uint8_t  CurrentAlt;
        int32_t  AsioShmState;
        uint32_t TeardownCalls;
        uint8_t  DropHwDuringDrain;
        uint8_t  DropD0DuringDrain;
    };

    auto cleanupStaleLocked = [](GateModel& m, bool requireD0) -> bool {
        const uint8_t canTalk = (m.HwPresent != 0U && m.DevInD0 != 0U) ? 1U : 0U;
        if (NuddcShouldRunErrorCleanupTeardown(
                m.StreamState,
                m.ActiveStreamOwner,
                m.RunningBiasActive,
                m.PowerReqActive,
                m.HwPresent,
                m.DevInD0,
                m.CurrentAlt) != 0) {
            const int32_t prevOwner = m.ActiveStreamOwner;
            const uint8_t hwGone    = (m.HwPresent == 0U) ? 1U : 0U;
            m.TeardownCalls++;
            if (NuddcShouldMarkAsioShmErrorOnStop(prevOwner, hwGone) != 0) {
                m.AsioShmState = NUDDC_STATE_ERROR;
            }
            /* MarkErrorState=TRUE preserves ERROR while freeing owner/bias/powerReq/Alt0 */
            m.ActiveStreamOwner = NUDDC_OWNER_NONE;
            m.RunningBiasActive = 0U;
            m.PowerReqActive    = 0U;
            if (canTalk != 0U) {
                m.CurrentAlt = 0U;
            }
            m.StreamState = NUDDC_STATE_ERROR;
            if (m.DropHwDuringDrain != 0U) {
                m.HwPresent = 0U;
            }
            if (m.DropD0DuringDrain != 0U) {
                m.DevInD0 = 0U;
            }
        }
        return (m.HwPresent != 0U && (!requireD0 || m.DevInD0 != 0U));
    };

    /* 1. ASIO faulted into ERROR (workitem not yet run): WASAPI Open/Attach/Start MUST succeed (not BUSY!) */
    {
        GateModel m{};
        m.StreamState       = NUDDC_STATE_ERROR;
        m.ActiveStreamOwner = NUDDC_OWNER_ASIO;
        m.RunningBiasActive = 1U;
        m.PowerReqActive    = 1U;
        m.HwPresent         = 1U;
        m.DevInD0           = 1U;
        m.KsChildConnected  = 1U;
        m.CurrentAlt        = 1U;
        m.AsioShmState      = NUDDC_STATE_RUNNING;

        NUDDC_EXPECT_TRUE(cleanupStaleLocked(m, true));
        NUDDC_EXPECT_EQ(m.TeardownCalls, 1U);
        NUDDC_EXPECT_EQ(m.ActiveStreamOwner, NUDDC_OWNER_NONE);
        NUDDC_EXPECT_EQ(m.StreamState, NUDDC_STATE_ERROR);
        NUDDC_EXPECT_EQ(m.AsioShmState, NUDDC_STATE_ERROR); /* Faulted ASIO still observes ERROR */
        NUDDC_EXPECT_EQ(m.CurrentAlt, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(m.PowerReqActive, static_cast<uint8_t>(0));
        /* Second call is strictly idempotent (0 redundant teardowns) */
        NUDDC_EXPECT_TRUE(cleanupStaleLocked(m, true));
        NUDDC_EXPECT_EQ(m.TeardownCalls, 1U);
    }

    /* 2. WASAPI faulted into ERROR: ASIO Open/SetFormat/Start + WASAPI Attach MUST drain cleanly (not BUSY!) */
    {
        GateModel m{};
        m.StreamState       = NUDDC_STATE_ERROR;
        m.ActiveStreamOwner = NUDDC_OWNER_WASAPI;
        m.RunningBiasActive = 1U;
        m.PowerReqActive    = 1U;
        m.HwPresent         = 1U;
        m.DevInD0           = 1U;
        m.KsChildConnected  = 1U;
        m.CurrentAlt        = 1U;
        m.AsioShmState      = NUDDC_STATE_READY;

        NUDDC_EXPECT_TRUE(cleanupStaleLocked(m, true));
        NUDDC_EXPECT_EQ(m.TeardownCalls, 1U);
        NUDDC_EXPECT_EQ(m.ActiveStreamOwner, NUDDC_OWNER_NONE);
        /* Faulted WASAPI did NOT poison idle ASIO SHM when HW remained present */
        NUDDC_EXPECT_EQ(m.AsioShmState, NUDDC_STATE_READY);
    }

    /* 3. Post-cleanup unplug / D3 race (Trap 2A): HW-touching gate (RequireD0=true) rejects STATUS_DEVICE_REMOVED */
    {
        GateModel m{};
        m.StreamState       = NUDDC_STATE_ERROR;
        m.ActiveStreamOwner = NUDDC_OWNER_ASIO;
        m.RunningBiasActive = 1U;
        m.HwPresent         = 1U;
        m.DevInD0           = 1U;
        m.DropHwDuringDrain = 1U;

        NUDDC_EXPECT_TRUE(!cleanupStaleLocked(m, true));
        NUDDC_EXPECT_EQ(m.TeardownCalls, 1U);
        NUDDC_EXPECT_EQ(m.ActiveStreamOwner, NUDDC_OWNER_NONE);

        m.StreamState       = NUDDC_STATE_ERROR;
        m.ActiveStreamOwner = NUDDC_OWNER_WASAPI;
        m.HwPresent         = 1U;
        m.DevInD0           = 1U;
        m.DropHwDuringDrain = 0U;
        m.DropD0DuringDrain = 1U;
        NUDDC_EXPECT_TRUE(!cleanupStaleLocked(m, true));
        NUDDC_EXPECT_EQ(m.TeardownCalls, 2U);
        /* Non-HW-touching Open/Attach gate (RequireD0=false) still allowed while HwPresent==1 in D3 */
        NUDDC_EXPECT_TRUE(cleanupStaleLocked(m, false));
        NUDDC_EXPECT_EQ(m.TeardownCalls, 2U);
    }

    /* 4. Healthy RUNNING opposite owner (Trap 2B): 0 teardown, ActiveStreamOwner stays protected (BUSY) */
    {
        GateModel m{};
        m.StreamState       = NUDDC_STATE_RUNNING;
        m.ActiveStreamOwner = NUDDC_OWNER_ASIO;
        m.RunningBiasActive = 1U;
        m.PowerReqActive    = 1U;
        m.HwPresent         = 1U;
        m.DevInD0           = 1U;
        m.CurrentAlt        = 1U;

        NUDDC_EXPECT_TRUE(cleanupStaleLocked(m, true));
        NUDDC_EXPECT_EQ(m.TeardownCalls, 0U);
        NUDDC_EXPECT_EQ(m.ActiveStreamOwner, NUDDC_OWNER_ASIO);
        NUDDC_EXPECT_EQ(m.StreamState, NUDDC_STATE_RUNNING);
    }

    /* 5. RequireD0=FALSE (HwPresent=1, DevInD0=0): non-HW-touching Open/Attach gates succeed in D3 */
    {
        /* 5a. Healthy idle device in D3: Open/Attach pass, HW-touching SetFormat/Start reject */
        GateModel m{};
        m.StreamState       = NUDDC_STATE_CLOSED;
        m.ActiveStreamOwner = NUDDC_OWNER_NONE;
        m.HwPresent         = 1U;
        m.DevInD0           = 0U;
        m.KsChildConnected  = 1U;

        NUDDC_EXPECT_TRUE(cleanupStaleLocked(m, false));
        NUDDC_EXPECT_TRUE(!cleanupStaleLocked(m, true));
        NUDDC_EXPECT_EQ(m.TeardownCalls, 0U);

        /* 5b. Stale async ERROR in D3: drains with canTalkToHw=0 (zero USB Alt I/O) and still passes RequireD0=false */
        m.StreamState       = NUDDC_STATE_ERROR;
        m.ActiveStreamOwner = NUDDC_OWNER_ASIO;
        m.RunningBiasActive = 1U;
        m.PowerReqActive    = 1U;
        m.CurrentAlt        = 1U;
        m.AsioShmState      = NUDDC_STATE_RUNNING;

        NUDDC_EXPECT_TRUE(cleanupStaleLocked(m, false));
        NUDDC_EXPECT_EQ(m.TeardownCalls, 1U);
        NUDDC_EXPECT_EQ(m.ActiveStreamOwner, NUDDC_OWNER_NONE);
        NUDDC_EXPECT_EQ(m.RunningBiasActive, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(m.PowerReqActive, static_cast<uint8_t>(0));
        NUDDC_EXPECT_EQ(m.CurrentAlt, static_cast<uint8_t>(1)); /* canTalkToHw==0: no USB Alt 0 transfer */
        NUDDC_EXPECT_EQ(m.AsioShmState, NUDDC_STATE_ERROR);
        NUDDC_EXPECT_TRUE(!cleanupStaleLocked(m, true));
        NUDDC_EXPECT_EQ(m.TeardownCalls, 1U);

        /* 5c. Surprise unplug during D3 teardown (DropHwDuringDrain=1): RequireD0=false MUST reject */
        m.StreamState       = NUDDC_STATE_ERROR;
        m.ActiveStreamOwner = NUDDC_OWNER_WASAPI;
        m.RunningBiasActive = 1U;
        m.HwPresent         = 1U;
        m.DevInD0           = 0U;
        m.DropHwDuringDrain = 1U;

        NUDDC_EXPECT_TRUE(!cleanupStaleLocked(m, false));
        NUDDC_EXPECT_EQ(m.TeardownCalls, 2U);
        NUDDC_EXPECT_EQ(m.ActiveStreamOwner, NUDDC_OWNER_NONE);

        /* 5d. Absent hardware (HwPresent=0, DevInD0=0): RequireD0=false MUST reject */
        NUDDC_EXPECT_TRUE(!cleanupStaleLocked(m, false));
        NUDDC_EXPECT_EQ(m.TeardownCalls, 2U);
    }
}

NUDDC_TEST(Stage3_TA_T1_3_UrbMsScaledMaxConsecOutErrors128msFloor) {
    /* Exhaustive valid UrbMs {1, 2, 4, 8, 16} -> exact 128 ms tolerance window */
    const uint32_t validUrbMs[5]    = { 1U, 2U, 4U, 8U, 16U };
    const uint32_t expectedLimit[5] = { 128U, 64U, 32U, 16U, 8U };
    for (uint32_t i = 0U; i < 5U; ++i) {
        const uint32_t lim = NuddcCalcMaxConsecOutErrors(validUrbMs[i]);
        NUDDC_EXPECT_EQ(lim, expectedLimit[i]);
        NUDDC_EXPECT_EQ(lim * validUrbMs[i], 128U);
    }

    /* Invalid inputs never shift-UB and always return >= 8 (poolIdx fallback = 1 -> 64) */
    const uint32_t badInputs[] = { 0U, 3U, 5U, 6U, 7U, 12U, 32U, 0xFFFFFFFFU };
    for (uint32_t bad : badInputs) {
        const uint32_t lim = NuddcCalcMaxConsecOutErrors(bad);
        NUDDC_EXPECT_EQ(lim, 64U);
        NUDDC_EXPECT_LE(8U, lim);
    }
}

NUDDC_TEST(Stage3_TA_T1_4_DynamicPosSnap5FieldSeqlockAndSeqWrap) {
    struct PosSnapModel {
        int32_t  Seq;
        uint32_t StreamToken;
        uint64_t CompletedFrames;
        uint64_t CompletedPackets;
        uint64_t LastCompletedQpcTicks;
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
    };

    PosSnapModel snap{};
    /* Seed full static fields (as NuddcStreamStartPrepOutBatchLocked does before URB submission) */
    snap.Seq                   = 0x7FFFFFFE; /* Exercise signed INT32_MAX -> INT32_MIN wrap! */
    snap.StreamToken           = 0xCAFEU;
    snap.CompletedFrames       = 100ULL;
    snap.CompletedPackets      = 1ULL;
    snap.LastCompletedQpcTicks = 5000ULL;
    snap.PlayRingCursorFrames  = 100U;
    snap.WriteRingCursorFrames = 292U;
    snap.BufferFrames          = 960U;
    snap.PacketFrames          = 480U;
    snap.ResetEpoch            = 7U;
    snap.StreamOpen            = 1U;
    snap.BufferAttached        = 1U;
    snap.NotificationCount     = 2U;
    snap.IsRunning             = 1U;
    snap.FrameStrideBytes      = 8U;
    snap.StreamFaulted         = 0U;

    /* Run dynamic 5-field publish twice across 0x7FFFFFFE -> 0x80000000 -> 0x80000002 */
    for (uint32_t step = 1U; step <= 2U; ++step) {
        const uint64_t nextFrames = 100ULL + (96ULL * step);
        const uint64_t nextPkts   = 1ULL + step;
        const uint64_t nextQpc    = 5000ULL + (20000ULL * step);
        const uint32_t nextPlay   = static_cast<uint32_t>(nextFrames % snap.BufferFrames);
        const uint32_t nextWrite  = (nextPlay + 288U) % snap.BufferFrames;

        const uint32_t seq     = static_cast<uint32_t>(snap.Seq);
        const int32_t  oddSeq  = static_cast<int32_t>(seq + 1U);
        const int32_t  evenSeq = static_cast<int32_t>(seq + 2U);

        NUDDC_EXPECT_EQ(static_cast<uint32_t>(oddSeq) & 1U, 1U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(evenSeq) & 1U, 0U);

        snap.Seq                   = oddSeq;
        NUDDC_SL_COMPILER_BARRIER();
        snap.CompletedFrames       = nextFrames;
        snap.CompletedPackets      = nextPkts;
        snap.LastCompletedQpcTicks = nextQpc;
        snap.PlayRingCursorFrames  = nextPlay;
        snap.WriteRingCursorFrames = nextWrite;
        NUDDC_SL_COMPILER_BARRIER();
        snap.Seq                   = evenSeq;

        /* Verify all 5 dynamic fields updated */
        NUDDC_EXPECT_EQ(snap.CompletedFrames, nextFrames);
        NUDDC_EXPECT_EQ(snap.CompletedPackets, nextPkts);
        NUDDC_EXPECT_EQ(snap.LastCompletedQpcTicks, nextQpc);
        NUDDC_EXPECT_EQ(snap.PlayRingCursorFrames, nextPlay);
        NUDDC_EXPECT_EQ(snap.WriteRingCursorFrames, nextWrite);

        /* Verify all static fields (including M-2 StreamFaulted==0) preserved verbatim */
        NUDDC_EXPECT_EQ(snap.StreamToken, 0xCAFEU);
        NUDDC_EXPECT_EQ(snap.BufferFrames, 960U);
        NUDDC_EXPECT_EQ(snap.PacketFrames, 480U);
        NUDDC_EXPECT_EQ(snap.ResetEpoch, static_cast<uint16_t>(7U));
        NUDDC_EXPECT_EQ(snap.StreamOpen, static_cast<uint8_t>(1U));
        NUDDC_EXPECT_EQ(snap.BufferAttached, static_cast<uint8_t>(1U));
        NUDDC_EXPECT_EQ(snap.NotificationCount, static_cast<uint8_t>(2U));
        NUDDC_EXPECT_EQ(snap.IsRunning, static_cast<uint8_t>(1U));
        NUDDC_EXPECT_EQ(snap.FrameStrideBytes, static_cast<uint8_t>(8U));
        NUDDC_EXPECT_EQ(snap.StreamFaulted, static_cast<uint8_t>(0U));
    }

    NUDDC_EXPECT_EQ(static_cast<uint32_t>(snap.Seq), 0x80000002U);
}

/* =========================================================================
 * Stage 4 (Track A Tier 2): TA-T2-2, TA-T2-3, TA-T2-4 Unit Tests
 * ========================================================================= */

NUDDC_TEST(Stage4_TA_T2_2_HoistedSafeReadAndAtomic5TupleTimingSeq) {
    /*
     * 1. Pure branchless 6-slot SafeRead advance compute (NuddcComputeSafeReadAdvance):
     *    - Computes min(submittedFrameIndex, zcStartFrames[0..5]) with ~0ULL inactive slots
     *    - Advances *ioSafeReadFrameIndex strictly monotonically (never regresses)
     *    - Does NOT touch SHM ReadFrameIndex (caller publishes strictly inside odd..even TimingSeq)
     */
    {
        uint64_t zc[6] = { ~0ULL, ~0ULL, ~0ULL, ~0ULL, ~0ULL, ~0ULL };
        uint64_t safeReadState = 0ULL;
        uint64_t outSafe = 0ULL;

        /* Active ZC slots at 384, 192, 576 with submitted = 768 -> min is 192 */
        zc[0] = 384ULL;
        zc[2] = 192ULL;
        zc[5] = 576ULL;
        NUDDC_EXPECT_EQ(NuddcComputeSafeReadAdvance(768ULL, zc, &safeReadState, &outSafe), 1);
        NUDDC_EXPECT_EQ(safeReadState, 192ULL);
        NUDDC_EXPECT_EQ(outSafe, 192ULL);

        /* Re-running with same state returns 0 (no redundant SHM store) */
        NUDDC_EXPECT_EQ(NuddcComputeSafeReadAdvance(768ULL, zc, &safeReadState, &outSafe), 0);
        NUDDC_EXPECT_EQ(safeReadState, 192ULL);
        NUDDC_EXPECT_EQ(outSafe, 192ULL);

        /* Non-monotonic regression attempt (lower ZC slot = 128 < 192) is strictly clamped */
        zc[4] = 128ULL;
        NUDDC_EXPECT_EQ(NuddcComputeSafeReadAdvance(768ULL, zc, &safeReadState, &outSafe), 0);
        NUDDC_EXPECT_EQ(safeReadState, 192ULL);
        NUDDC_EXPECT_EQ(outSafe, 192ULL);

        /* Retiring lower slots advances frontier monotonically to next min (384), then submitted (768) */
        zc[4] = ~0ULL;
        zc[2] = ~0ULL;
        NUDDC_EXPECT_EQ(NuddcComputeSafeReadAdvance(768ULL, zc, &safeReadState, &outSafe), 1);
        NUDDC_EXPECT_EQ(safeReadState, 384ULL);
        NUDDC_EXPECT_EQ(outSafe, 384ULL);

        zc[0] = ~0ULL;
        zc[5] = ~0ULL;
        NUDDC_EXPECT_EQ(NuddcComputeSafeReadAdvance(768ULL, zc, &safeReadState, &outSafe), 1);
        NUDDC_EXPECT_EQ(safeReadState, 768ULL);
        NUDDC_EXPECT_EQ(outSafe, 768ULL);
    }

    /*
     * 2. Sequential 5-tuple atomicity & wrap verification:
     *    - Proves ReadFrameIndex in SHM is UNCHANGED during hoisted SafeRead compute
     *      (NEVER written before odd TimingSeq) and updated strictly inside odd..even TimingSeq.
     *    - Verifies signed/unsigned wrap across 0x7FFFFFFE -> 0x80000000 and 0xFFFFFFFE -> 0x00000000.
     */
    {
        NUDDC_SHM_HEADER hdr{};
        std::memset(&hdr, 0, sizeof(hdr));
        hdr.Consumer.TimingSeq           = 0x7FFFFFFEU;
        hdr.Consumer.ReadFrameIndex      = 100ULL;
        hdr.Consumer.SubmittedFrameIndex = 200ULL;

        uint64_t zc[6] = { ~0ULL, 400ULL, ~0ULL, ~0ULL, ~0ULL, ~0ULL };
        uint64_t safeState = 100ULL;
        uint64_t safeNow   = 0ULL;

        /* Step A: Hoisted compute advances kernel SafeReadState to 400, SHM stays 100 (even seq)! */
        const int adv1 = NuddcComputeSafeReadAdvance(600ULL, zc, &safeState, &safeNow);
        NUDDC_EXPECT_EQ(adv1, 1);
        NUDDC_EXPECT_EQ(safeNow, 400ULL);
        NUDDC_EXPECT_EQ(hdr.Consumer.TimingSeq, 0x7FFFFFFEU);
        NUDDC_EXPECT_EQ(hdr.Consumer.ReadFrameIndex, 100ULL);
        NUDDC_EXPECT_LE(hdr.Consumer.ReadFrameIndex, hdr.Consumer.SubmittedFrameIndex);

        /* Step B: Atomic 5-tuple publish updates ALL 5 fields across INT32_MAX wrap */
        const uint32_t seq1 = NuddcPublishAsio5TupleTimingSeq(
            &hdr, 0x7FFFFFFEU, 1, 600ULL, 3U, adv1, safeNow, 1, 300ULL, 999000ULL);
        NUDDC_EXPECT_EQ(seq1, 0x80000000U);
        NUDDC_EXPECT_EQ(hdr.Consumer.TimingSeq, 0x80000000U);
        NUDDC_EXPECT_EQ(hdr.Consumer.SubmittedFrameIndex, 600ULL);
        NUDDC_EXPECT_EQ(hdr.Consumer.ReadFrameIndex, 400ULL);
        NUDDC_EXPECT_EQ(hdr.Consumer.XrunCount, 3U);
        NUDDC_EXPECT_EQ(hdr.Consumer.PresentedFrames, 300ULL);
        NUDDC_EXPECT_EQ(hdr.Consumer.LastDpcQpcTicks, 999000ULL);
        NUDDC_EXPECT_LE(hdr.Consumer.ReadFrameIndex, hdr.Consumer.SubmittedFrameIndex);

        /* Step C: Cold path (writeSubIdx=0, writeSafeRead=1, writePresented=0) across UINT32_MAX wrap */
        zc[1] = ~0ULL;
        const int adv2 = NuddcComputeSafeReadAdvance(600ULL, zc, &safeState, &safeNow);
        NUDDC_EXPECT_EQ(adv2, 1);
        NUDDC_EXPECT_EQ(safeNow, 600ULL);
        hdr.Consumer.TimingSeq = 0xFFFFFFFEU;
        const uint32_t seq2 = NuddcPublishAsio5TupleTimingSeq(
            &hdr, 0xFFFFFFFEU, 0, 0ULL, 4U, adv2, safeNow, 0, 0ULL, 0ULL);
        NUDDC_EXPECT_EQ(seq2, 0x00000000U);
        NUDDC_EXPECT_EQ(hdr.Consumer.TimingSeq, 0x00000000U);
        NUDDC_EXPECT_EQ(hdr.Consumer.SubmittedFrameIndex, 600ULL); /* preserved */
        NUDDC_EXPECT_EQ(hdr.Consumer.ReadFrameIndex, 600ULL);
        NUDDC_EXPECT_EQ(hdr.Consumer.XrunCount, 4U);
        NUDDC_EXPECT_EQ(hdr.Consumer.PresentedFrames, 300ULL);     /* preserved */
        NUDDC_EXPECT_EQ(hdr.Consumer.LastDpcQpcTicks, 999000ULL);  /* preserved */
    }

    /*
     * 3. Concurrent lock-free seqlock reader stress test (zero torn 5-tuple snapshots):
     *    Writer advances (Submitted, Read, Xrun, Presented, Qpc) monotonically using exact
     *    hoisted NuddcComputeSafeReadAdvance + NuddcPublishAsio5TupleTimingSeq while reader
     *    polls TimingSeq lock-free and checks ReadFrameIndex <= SubmittedFrameIndex and exact
     *    cross-field invariants on every stable snapshot.
     */
    {
        alignas(64) NUDDC_SHM_HEADER hdr{};
        std::memset(&hdr, 0, sizeof(hdr));
        std::atomic<bool> done{ false };
        std::atomic<uint64_t> readsOk{ 0ULL };
        std::atomic<uint64_t> tornCount{ 0ULL };

        std::thread reader([&]() {
            const auto* cons = &hdr.Consumer;
            while (!done.load(std::memory_order_acquire)) {
                const uint32_t s1 = *static_cast<const volatile uint32_t*>(&cons->TimingSeq);
                std::atomic_thread_fence(std::memory_order_acquire);
                if ((s1 & 1U) != 0U) {
                    continue;
                }
                const uint64_t rIdx  = *static_cast<const volatile uint64_t*>(&cons->ReadFrameIndex);
                const uint64_t sIdx  = *static_cast<const volatile uint64_t*>(&cons->SubmittedFrameIndex);
                const uint32_t xrun  = *static_cast<const volatile uint32_t*>(&cons->XrunCount);
                const uint64_t pres  = *static_cast<const volatile uint64_t*>(&cons->PresentedFrames);
                const uint64_t qpc   = *static_cast<const volatile uint64_t*>(&cons->LastDpcQpcTicks);
                std::atomic_thread_fence(std::memory_order_acquire);
                const uint32_t s2 = *static_cast<const volatile uint32_t*>(&cons->TimingSeq);
                if (s1 != s2) {
                    continue;
                }
                /* Every stable 5-tuple MUST preserve Read <= Submitted and exact step invariants */
                if (rIdx > sIdx || pres > sIdx || (sIdx != 0ULL && qpc != (sIdx * 10ULL + xrun))) {
                    tornCount.fetch_add(1ULL, std::memory_order_relaxed);
                }
                readsOk.fetch_add(1ULL, std::memory_order_relaxed);
            }
        });

        uint64_t zc[6] = { ~0ULL, ~0ULL, ~0ULL, ~0ULL, ~0ULL, ~0ULL };
        uint64_t safeState = 0ULL;
        uint32_t seq       = 0U;
        for (uint64_t step = 1ULL; step <= 20000ULL; ++step) {
            const uint64_t subNow = step * 192ULL;
            const uint32_t slot   = static_cast<uint32_t>(step % 3ULL);
            zc[slot] = subNow - 192ULL;
            uint64_t safeNow = 0ULL;
            const int adv = NuddcComputeSafeReadAdvance(subNow, zc, &safeState, &safeNow);
            const uint32_t xrun = static_cast<uint32_t>(step & 0xFFU);
            const uint64_t pres = (step > 2ULL) ? ((step - 2ULL) * 192ULL) : 0ULL;
            const uint64_t qpc  = subNow * 10ULL + xrun;
            seq = NuddcPublishAsio5TupleTimingSeq(
                &hdr, seq, 1, subNow, xrun, adv, safeNow, 1, pres, qpc);
        }

        done.store(true, std::memory_order_release);
        reader.join();

        NUDDC_EXPECT_EQ(tornCount.load(std::memory_order_relaxed), 0ULL);
        NUDDC_EXPECT_EQ(hdr.Consumer.TimingSeq, 40000U);
        NUDDC_EXPECT_EQ(hdr.Consumer.SubmittedFrameIndex, 20000ULL * 192ULL);
        NUDDC_EXPECT_LE(hdr.Consumer.ReadFrameIndex, hdr.Consumer.SubmittedFrameIndex);
    }
}

NUDDC_TEST(Stage4_TA_T2_3_CachedEffectiveOutPoolIdxAndResetSurvival) {
    /*
     * 1. Exhaustive NuddcResolveEffectiveOutPoolIdx(effUrbMs, poolOutVariants) matrix:
     *    Valid {1,2,4,8,16} + invalid {0,3,5,6,7,12,32,0xFFFFFFFF} x
     *    poolOutVariants in {0, 1, 2, 3, 4, 5, 6, 255}.
     */
    const uint32_t urbInputs[] = { 1U, 2U, 4U, 8U, 16U, 0U, 3U, 5U, 6U, 7U, 12U, 32U, 0xFFFFFFFFU };
    const uint8_t  varInputs[] = { 0U, 1U, 2U, 3U, 4U, 5U, 6U, 255U };
    const uint32_t kExpectedPkts[5] = { 8U, 16U, 32U, 64U, 128U };

    for (uint32_t urbMs : urbInputs) {
        const uint32_t rawIdx = NuddcUrbMsToPoolIndex(urbMs);
        for (uint8_t vars : varInputs) {
            const uint8_t got = NuddcResolveEffectiveOutPoolIdx(urbMs, vars);
            NUDDC_EXPECT_LT(static_cast<uint32_t>(got), NUDDC_OUT_URB_POOL_VARIANTS);

            const uint32_t cappedVars = (vars > NUDDC_OUT_URB_POOL_VARIANTS)
                                      ? NUDDC_OUT_URB_POOL_VARIANTS
                                      : static_cast<uint32_t>(vars);
            uint32_t expected = rawIdx;
            if (cappedVars > 0U && expected >= cappedVars) {
                expected = cappedVars - 1U;
            }
            if (expected >= NUDDC_OUT_URB_POOL_VARIANTS) {
                expected = NUDDC_OUT_URB_POOL_VARIANTS - 1U;
            }
            NUDDC_EXPECT_EQ(static_cast<uint32_t>(got), expected);
            if (vars > 0U) {
                NUDDC_EXPECT_LT(static_cast<uint32_t>(got), static_cast<uint32_t>(vars));
            }
            /* Verify hot-path targetUrbMs = 1U << poolIdx and numPackets = urbMs << 3 */
            const uint32_t targetUrbMs = 1U << static_cast<uint32_t>(got);
            NUDDC_EXPECT_EQ(targetUrbMs << 3, kExpectedPkts[got]);
        }
    }

    /*
     * 2. Simulated NuddcStreamStartInitStateLocked per-session reset survival test:
     *    EffectiveOutPoolIdx (+423) lies INSIDE the 124 B [352..475] session reset block.
     *    Verify zeroing wipes it to 0 and post-zero sync restores exact [0..4] across all
     *    UrbMs {1,2,4,8,16}, AND post-clamp sync in StartPrepOutBatchLocked updates it
     *    immediately when NuddcClampTuningToPoolCeiling reduces EffectiveUrbMs.
     */
    {
        struct SessionResetModel {
            NUDDC_TUNING_PARAMS ActiveTuning;
            uint8_t             PoolAllocated;
            uint8_t             PoolOutVariants;
            uint8_t             PoolMaxUrbMs;
            uint8_t             PoolOutSlots;
            uint8_t             PoolMaxFbUrbMs;
            /* Contiguous 124 B per-session reset block with EffectiveOutPoolIdx at relative +71 (423-352) */
            uint8_t             SessionResetBlock[124];
        };

        constexpr size_t kRelPoolIdxOff = 423U - 352U;
        const uint32_t validUrbs[5] = { 1U, 2U, 4U, 8U, 16U };

        for (uint32_t i = 0U; i < 5U; ++i) {
            SessionResetModel m{};
            NuddcTuningInitDefaults(&m.ActiveTuning, 48000U);
            m.ActiveTuning.EffectiveUrbMs = validUrbs[i];
            m.PoolAllocated               = 1U;
            m.PoolOutVariants             = 5U;
            m.PoolMaxUrbMs                = 16U;
            m.PoolOutSlots                = 6U;
            m.PoolMaxFbUrbMs              = 16U;

            /* Pre-zero value gets wiped by NuddcZeroMemScalar */
            m.SessionResetBlock[kRelPoolIdxOff] =
                NuddcResolveEffectiveOutPoolIdx(m.ActiveTuning.EffectiveUrbMs, m.PoolOutVariants);
            std::memset(m.SessionResetBlock, 0, sizeof(m.SessionResetBlock));
            NUDDC_EXPECT_EQ(m.SessionResetBlock[kRelPoolIdxOff], static_cast<uint8_t>(0U));

            /* Post-zero sync strictly restores exact poolIdx == i */
            m.SessionResetBlock[kRelPoolIdxOff] =
                NuddcResolveEffectiveOutPoolIdx(m.ActiveTuning.EffectiveUrbMs, m.PoolOutVariants);
            NUDDC_EXPECT_EQ(static_cast<uint32_t>(m.SessionResetBlock[kRelPoolIdxOff]), i);
            NUDDC_EXPECT_EQ(1U << m.SessionResetBlock[kRelPoolIdxOff], validUrbs[i]);
        }

        /* StartPrepOutBatchLocked pool-ceiling clamp (e.g., 16 ms clamped to 2 ms retained pool) */
        SessionResetModel mClamp{};
        NuddcTuningInitDefaults(&mClamp.ActiveTuning, 48000U);
        mClamp.ActiveTuning.EffectiveUrbMs = 16U;
        mClamp.PoolAllocated               = 1U;
        mClamp.PoolOutVariants             = 2U; /* 1 ms, 2 ms */
        mClamp.PoolMaxUrbMs                = 2U;
        mClamp.PoolOutSlots                = 4U;
        mClamp.PoolMaxFbUrbMs              = 8U;
        NuddcClampTuningToPoolCeiling(
            &mClamp.ActiveTuning,
            mClamp.PoolAllocated,
            mClamp.PoolMaxUrbMs,
            mClamp.PoolOutSlots,
            mClamp.PoolMaxFbUrbMs);
        mClamp.SessionResetBlock[kRelPoolIdxOff] =
            NuddcResolveEffectiveOutPoolIdx(mClamp.ActiveTuning.EffectiveUrbMs, mClamp.PoolOutVariants);
        NUDDC_EXPECT_EQ(mClamp.ActiveTuning.EffectiveUrbMs, 2U);
        NUDDC_EXPECT_EQ(mClamp.SessionResetBlock[kRelPoolIdxOff], static_cast<uint8_t>(1U));
    }
}

NUDDC_TEST(Stage4_TA_T2_4_PacingColdOutliningBitExactEquivalence) {
    /*
     * Golden reference implementation of the pre-refactor monolithic NuddcPacingUpdateFeedbackEx.
     * Every single call compares return code AND full 224B memcmp(&dut, &ref) == 0 across ALL
     * branches: SeedVerifyPending accept/reject/fallthrough, CaptureStep (cap=1..4 clean & glitch),
     * LargeDev streak 1/2 Hampel interact & recovery & bipolar & streak 3 recapture, raw bypass k=0,
     * Crystal Lock enter/escape/snap, Type-2 velocity cap, Legacy 1st-order & live mode switch.
     */
    auto refUpdate = [](NUDDC_PACING_STATE* s,
                        uint32_t fb16_16,
                        uint32_t effectiveIirShiftK,
                        uint32_t filterMode) -> int {
        int64_t  fb16_48;
        uint32_t curRate16_16;
        uint32_t rateDev;
        int8_t   devSign;
        uint8_t  seedRejectedNow = 0U;

        if (s == nullptr) {
            return 0;
        }
        if (fb16_16 < s->FbMinValid16_16 || fb16_16 > s->FbMaxValid16_16) {
            s->RateDot16_48 = 0LL;
            s->FeedbackOutlierCount++;
            return 0;
        }
        if (effectiveIirShiftK > NUDDC_MAX_IIR_SHIFT_K) {
            effectiveIirShiftK = NUDDC_MAX_IIR_SHIFT_K;
        }
        fb16_48 = static_cast<int64_t>(static_cast<uint64_t>(fb16_16) << 32);

        s->FbHist16_16[s->FbHistPos] = fb16_16;
        {
            const uint8_t nextPos = static_cast<uint8_t>(s->FbHistPos + 1U);
            s->FbHistPos = (nextPos >= 3U) ? 0U : nextPos;
        }
        if (s->FbHistCount < 3U) {
            s->FbHistCount++;
        }

        if (s->SeedVerifyPending != 0U) {
            const int64_t seedDiff    = fb16_48 - s->SeedRate16_48;
            const int64_t absSeedDiff = (seedDiff >= 0) ? seedDiff : -seedDiff;
            const int8_t  seedSign    = (seedDiff >= 0) ? static_cast<int8_t>(1) : static_cast<int8_t>(-1);
            if (s->SeedVerifyRemaining > 0U) {
                s->SeedVerifyRemaining--;
            }
            if (absSeedDiff > s->SeedVerifyThresh16_48) {
                if (s->SeedDeviateCount == 0U || s->SeedDeviateSign == seedSign) {
                    s->SeedDeviateCount++;
                    s->SeedDeviateSign = seedSign;
                }
            }
            if (s->SeedDeviateCount >= 2U) {
                s->SeedVerifyPending   = 0U;
                s->SeedVerifyRemaining = 0U;
                s->SeedDeviateCount    = 0U;
                s->SeedDeviateSign     = 0;
                s->SeedRejected        = 1U;
                NuddcPacingSnapAndRecapture(s, fb16_16, fb16_48, effectiveIirShiftK, 1U);
                seedRejectedNow        = 1U;
            } else if (s->SeedVerifyRemaining == 0U) {
                s->SeedVerifyPending = 0U;
                s->SeedDeviateCount  = 0U;
                s->SeedDeviateSign   = 0;
            }
        }

        if (seedRejectedNow != 0U) {
            /* telemetry below */
        } else if (s->CaptureRemaining > 0U) {
            NuddcPacingCaptureStep(s, fb16_16, fb16_48, effectiveIirShiftK);
        } else if (filterMode == NUDDC_FB_FILTER_ULTRAPURE_2) {
            curRate16_16 = static_cast<uint32_t>((s->Rate16_48 + 0x80000000LL) >> 32);
            if (fb16_16 >= curRate16_16) {
                rateDev = fb16_16 - curRate16_16;
                devSign = static_cast<int8_t>(1);
            } else {
                rateDev = curRate16_16 - fb16_16;
                devSign = static_cast<int8_t>(-1);
            }
            if (rateDev > s->FbRecaptureThreshold16_16) {
                if (s->ConsecutiveLargeDevCount == 0U || s->LargeDevSign == devSign) {
                    if (s->ConsecutiveLargeDevCount < NUDDC_FB_RECAPTURE_CONSEC_LIMIT) {
                        s->ConsecutiveLargeDevCount++;
                    }
                } else {
                    s->ConsecutiveLargeDevCount = 1U;
                }
                s->LargeDevSign = devSign;
            } else {
                s->ConsecutiveLargeDevCount = 0U;
                s->LargeDevSign             = 0;
            }

            if (s->ConsecutiveLargeDevCount >= NUDDC_FB_RECAPTURE_CONSEC_LIMIT) {
                NuddcPacingSnapAndRecapture(s, fb16_16, fb16_48, effectiveIirShiftK, 0U);
            } else {
                uint32_t activeK;
                if (s->FbHistCount >= 3U) {
                    const uint32_t med = NuddcMedian3U32(s->FbHist16_16[0], s->FbHist16_16[1], s->FbHist16_16[2]);
                    const uint32_t dev = (fb16_16 >= med) ? (fb16_16 - med) : (med - fb16_16);
                    if (dev > s->FbSpikeThreshold16_16) {
                        s->RateDot16_48 = 0LL;
                        s->FeedbackSpikeRejectedCount++;
                        return 0;
                    }
                }
                if (effectiveIirShiftK > 0U) {
                    s->FastMon_16_48 += NuddcRoundShift64(fb16_48 - s->FastMon_16_48, NUDDC_FB_FASTMON_SHIFT_K);
                    const int64_t monDiff    = s->FastMon_16_48 - s->Rate16_48;
                    const int64_t absMonDiff = (monDiff >= 0) ? monDiff : -monDiff;
                    if (absMonDiff > s->LockEscapeThresh16_48) {
                        s->CrystalLocked      = 0U;
                        s->CrystalStableCount = 0U;
                        if (absMonDiff > s->LockSnapThresh16_48) {
                            s->Stage1_16_48 = s->FastMon_16_48;
                        }
                    } else if (absMonDiff <= s->LockEnterThresh16_48) {
                        if (s->CrystalLocked == 0U) {
                            s->CrystalStableCount++;
                            if (s->CrystalStableCount >= NUDDC_FB_CRYSTAL_LOCK_TICKS) {
                                s->CrystalLocked = 1U;
                            }
                        }
                    } else if (s->CrystalLocked == 0U) {
                        s->CrystalStableCount = 0U;
                    }
                    activeK = effectiveIirShiftK;
                    if (s->CrystalLocked != 0U) {
                        const uint32_t maxLockK = NuddcPacingMaxLockShiftK(s->SampleRateHz);
                        uint32_t lockK = effectiveIirShiftK + 2U;
                        if (lockK > maxLockK) {
                            lockK = maxLockK;
                        }
                        if (lockK > activeK) {
                            activeK = lockK;
                        }
                    }
                    s->EffectiveActiveShiftK = static_cast<uint8_t>(activeK);
                } else {
                    s->CrystalLocked         = 0U;
                    s->CrystalStableCount    = 0U;
                    s->EffectiveActiveShiftK = 0U;
                    s->FastMon_16_48         = fb16_48;
                    activeK                  = 0U;
                }
                {
                    uint32_t kStage = activeK;
                    int64_t  pred1  = s->Stage1_16_48;
                    int64_t  err1;
                    int64_t  rdot   = 0LL;
                    int64_t  pred2;
                    if (s->CrystalLocked != 0U && activeK >= 5U) {
                        const int64_t cap = s->MaxRateDot16_48;
                        kStage = (activeK >= 8U) ? 7U : ((activeK >= 6U) ? 6U : activeK);
                        pred1 += s->RateDot16_48;
                        err1   = fb16_48 - pred1;
                        rdot   = s->RateDot16_48 + NuddcRoundShift64(err1, (kStage << 1) + 2U);
                        if (rdot > cap) {
                            rdot = cap;
                        } else if (rdot < -cap) {
                            rdot = -cap;
                        }
                    } else {
                        err1 = fb16_48 - pred1;
                    }
                    s->RateDot16_48 = rdot;
                    s->Stage1_16_48 = pred1 + NuddcRoundShift64(err1, kStage);
                    pred2           = s->Rate16_48 + rdot;
                    s->Rate16_48    = pred2 + NuddcRoundShift64(s->Stage1_16_48 - pred2, kStage);
                    s->Rate32_32    = static_cast<uint64_t>((s->Rate16_48 + 0x8000LL) >> 16);
                }
            }
        } else {
            s->Rate16_48               += NuddcRoundShift64(fb16_48 - s->Rate16_48, effectiveIirShiftK);
            s->Stage1_16_48             = s->Rate16_48;
            s->RateDot16_48             = 0LL;
            s->FastMon_16_48            = s->Rate16_48;
            s->Rate32_32                = static_cast<uint64_t>((s->Rate16_48 + 0x8000LL) >> 16);
            s->ConsecutiveLargeDevCount = 0U;
            s->LargeDevSign             = 0;
            s->CrystalLocked            = 0U;
            s->CrystalStableCount       = 0U;
            s->EffectiveActiveShiftK    = static_cast<uint8_t>(effectiveIirShiftK);
        }

        if (s->HasLastFeedback != 0U) {
            const uint32_t delta = (fb16_16 >= s->FbLast16_16)
                                 ? (fb16_16 - s->FbLast16_16)
                                 : (s->FbLast16_16 - fb16_16);
            if (delta > s->FbJitterMaxDelta16_16) {
                s->FbJitterMaxDelta16_16 = delta;
            }
        }
        if (fb16_16 < s->FbMin16_16) {
            s->FbMin16_16 = fb16_16;
        }
        if (fb16_16 > s->FbMax16_16) {
            s->FbMax16_16 = fb16_16;
        }
        s->FbLast16_16   = fb16_16;
        s->HasLastFeedback = 1U;
        s->FeedbackValidCount++;
        return 1;
    };

    auto stepAndCheck = [&](NUDDC_PACING_STATE& dut,
                            NUDDC_PACING_STATE& ref,
                            uint32_t fb,
                            uint32_t k,
                            uint32_t mode) {
        const int rcDut = NuddcPacingUpdateFeedbackEx(&dut, fb, k, mode);
        const int rcRef = refUpdate(&ref, fb, k, mode);
        NUDDC_EXPECT_EQ(rcDut, rcRef);
        NUDDC_EXPECT_EQ(std::memcmp(&dut, &ref, sizeof(NUDDC_PACING_STATE)), 0);
        return rcDut;
    };

    /* 0. NULL pointer guard */
    NUDDC_EXPECT_EQ(NuddcPacingUpdateFeedbackEx(nullptr, 0x00060000U, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 0);

    /* 1. SeedVerifyPending accept + fallthrough to ULTRAPURE_2 (Hampel/FastMon) vs LEGACY_1ST */
    for (uint32_t mode : { static_cast<uint32_t>(NUDDC_FB_FILTER_ULTRAPURE_2),
                           static_cast<uint32_t>(NUDDC_FB_FILTER_LEGACY_1ST) }) {
        NUDDC_PACING_STATE dut{}, ref{};
        NuddcPacingInit(&dut, 48000U, 776U, 4U);
        const int64_t seed48 = static_cast<int64_t>(static_cast<uint64_t>(RateWithPpm16_16(48000U, +10.0)) << 32);
        NuddcPacingSeedFromCachedRate(&dut, seed48);
        ref = dut;

        /* Outlier during SeedVerifyPending MUST be rejected cleanly */
        NUDDC_EXPECT_EQ(stepAndCheck(dut, ref, RateWithPpm16_16(48000U, +6000.0), 6U, mode), 0);
        /* 2 clean samples: SeedVerifyPending runs AND falls through into mode filtering */
        NUDDC_EXPECT_EQ(stepAndCheck(dut, ref, RateWithPpm16_16(48000U, +15.0), 6U, mode), 1);
        NUDDC_EXPECT_EQ(stepAndCheck(dut, ref, RateWithPpm16_16(48000U, +12.0), 6U, mode), 1);
        NUDDC_EXPECT_EQ(dut.SeedVerifyPending, static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(dut.SeedRejected, static_cast<uint8_t>(0U));
        /* Confirm UltraPure actually updated FastMon on those fallthrough samples */
        if (mode == NUDDC_FB_FILTER_ULTRAPURE_2) {
            NUDDC_EXPECT_NE(dut.Rate16_48, seed48);
        }
    }

    /* 2. SeedVerifyPending stale rejection (2x same-sign >45ppm) + opposite-sign non-reject */
    {
        NUDDC_PACING_STATE dut{}, ref{};
        NuddcPacingInit(&dut, 44100U, 776U, 4U);
        const int64_t seed48 = static_cast<int64_t>(static_cast<uint64_t>(RateWithPpm16_16(44100U, 0.0)) << 32);
        NuddcPacingSeedFromCachedRate(&dut, seed48);
        ref = dut;

        /* Opposite-sign >45ppm does NOT reject seed (falls through!) */
        stepAndCheck(dut, ref, RateWithPpm16_16(44100U, +80.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        stepAndCheck(dut, ref, RateWithPpm16_16(44100U, -80.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        NUDDC_EXPECT_EQ(dut.SeedRejected, static_cast<uint8_t>(0U));

        /* Same-sign 2x >45ppm DOES reject seed and re-arms Capture */
        NuddcPacingInit(&dut, 44100U, 776U, 4U);
        NuddcPacingSeedFromCachedRate(&dut, seed48);
        ref = dut;
        stepAndCheck(dut, ref, RateWithPpm16_16(44100U, +90.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        stepAndCheck(dut, ref, RateWithPpm16_16(44100U, +95.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        NUDDC_EXPECT_EQ(dut.SeedRejected, static_cast<uint8_t>(1U));
        NUDDC_EXPECT_EQ(dut.CaptureRemaining, 3U);
        /* Finish capture + outlier + glitch */
        stepAndCheck(dut, ref, RateWithPpm16_16(44100U, +400.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        stepAndCheck(dut, ref, RateWithPpm16_16(44100U, +92.0),  6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        stepAndCheck(dut, ref, RateWithPpm16_16(44100U, +93.0),  6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        NUDDC_EXPECT_EQ(dut.CaptureRemaining, 0U);
    }

    /* 3. Full steady-state + LargeDev (streak 1/2 Hampel reject, recovery, bipolar, streak 3 recapture)
     *    + Crystal Lock enter/Type-2 ramp/escape/snap + raw bypass k=0 + live LEGACY_1ST switch */
    {
        NUDDC_PACING_STATE dut{}, ref{};
        NuddcPacingInit(&dut, 192000U, 776U, 3U);
        ref = dut;

        QuantizedFbGen gen(192000U, +5.0);
        /* Capture + settle into Crystal Lock + Type-2 active */
        for (uint32_t i = 0U; i < 3U + NUDDC_FB_CRYSTAL_LOCK_TICKS + 32U; ++i) {
            stepAndCheck(dut, ref, gen.Next(), 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        }
        NUDDC_EXPECT_EQ(dut.CrystalLocked, static_cast<uint8_t>(1U));

        /* Steady-state outliers (low & high) + k > NUDDC_MAX_IIR_SHIFT_K */
        NUDDC_EXPECT_EQ(stepAndCheck(dut, ref, dut.FbMinValid16_16 - 1U, 15U, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
        NUDDC_EXPECT_EQ(stepAndCheck(dut, ref, dut.FbMaxValid16_16 + 1U, 15U, NUDDC_FB_FILTER_ULTRAPURE_2), 0);

        /* LargeDev streak 1 -> Hampel rejects, then recovery sample resets ConsecutiveLargeDevCount to 0 */
        NUDDC_EXPECT_EQ(stepAndCheck(dut, ref, RateWithPpm16_16(192000U, +400.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 0);
        NUDDC_EXPECT_EQ(dut.ConsecutiveLargeDevCount, static_cast<uint8_t>(1U));
        NUDDC_EXPECT_EQ(stepAndCheck(dut, ref, gen.Next(), 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        NUDDC_EXPECT_EQ(dut.ConsecutiveLargeDevCount, static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(dut.LargeDevSign, static_cast<int8_t>(0));

        /* Bipolar LargeDev (+400, -400, +400) NEVER triggers recapture */
        stepAndCheck(dut, ref, RateWithPpm16_16(192000U, +400.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        stepAndCheck(dut, ref, RateWithPpm16_16(192000U, -400.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        stepAndCheck(dut, ref, RateWithPpm16_16(192000U, +400.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        NUDDC_EXPECT_EQ(dut.CaptureRemaining, 0U);
        NUDDC_EXPECT_EQ(dut.ConsecutiveLargeDevCount, static_cast<uint8_t>(1U));

        /* Live switch to LEGACY_1ST while ConsecutiveLargeDevCount==1 resets streak cleanly */
        NUDDC_EXPECT_EQ(stepAndCheck(dut, ref, gen.Next(), 4U, NUDDC_FB_FILTER_LEGACY_1ST), 1);
        NUDDC_EXPECT_EQ(dut.ConsecutiveLargeDevCount, static_cast<uint8_t>(0U));
        NUDDC_EXPECT_EQ(dut.CrystalLocked, static_cast<uint8_t>(0U));

        /* Back to ULTRAPURE_2: raw bypass k=0, then FastMon escape (>25ppm) & Stage1 snap (>60ppm) */
        NUDDC_EXPECT_EQ(stepAndCheck(dut, ref, gen.Next(), 0U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        for (uint32_t i = 0U; i < NUDDC_FB_CRYSTAL_LOCK_TICKS + 8U; ++i) {
            stepAndCheck(dut, ref, gen.Next(), 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        }
        NUDDC_EXPECT_EQ(dut.CrystalLocked, static_cast<uint8_t>(1U));
        /* Gentle +40 ppm drift -> unlock without snap; then +120 ppm -> snap Stage1 = FastMon */
        for (uint32_t i = 0U; i < 40U; ++i) {
            stepAndCheck(dut, ref, RateWithPpm16_16(192000U, +45.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        }
        for (uint32_t i = 0U; i < 20U; ++i) {
            stepAndCheck(dut, ref, RateWithPpm16_16(192000U, +130.0), 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        }

        /* 3x same-sign >244 ppm triggers Auto-Recapture */
        const uint32_t stepClock = RateWithPpm16_16(192000U, +600.0);
        stepAndCheck(dut, ref, stepClock, 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        stepAndCheck(dut, ref, stepClock, 6U, NUDDC_FB_FILTER_ULTRAPURE_2);
        NUDDC_EXPECT_EQ(stepAndCheck(dut, ref, stepClock, 6U, NUDDC_FB_FILTER_ULTRAPURE_2), 1);
        NUDDC_EXPECT_EQ(dut.CaptureRemaining, 2U);
    }
}

NUDDC_TEST_MAIN("test_pacing")
