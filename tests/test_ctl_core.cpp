/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * test_ctl_core.cpp - Directly exercises production ctl/ctl_core.cpp:
 *   1. Tuning preset parsing & rate-adaptive BuildPresetTuning bounds
 *   2. Production ParseTuneArgs option coverage & validation
 *   3. Formatting helpers (clamps, contiguous DMA, ExtFlags, supported rates, fixed-point, PPM)
 *   4. Win32 device disconnect error classification
 *   5. Cooperative console-close cleanup guard
 */

#include "ctl_core.h"
#include "test_framework.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

using namespace nuddc;

NUDDC_TEST(PresetParsingAndBuildBounds) {
    TuningPreset preset = TuningPreset::UltraQuiet;

    NUDDC_EXPECT_TRUE(ParseTuningPreset("ultra-quiet", preset));
    NUDDC_EXPECT_EQ(preset, TuningPreset::UltraQuiet);
    NUDDC_EXPECT_EQ(std::string(TuningPresetToString(preset)), std::string("ultra-quiet"));

    NUDDC_EXPECT_TRUE(ParseTuningPreset("balanced", preset));
    NUDDC_EXPECT_EQ(preset, TuningPreset::Balanced);
    NUDDC_EXPECT_EQ(std::string(TuningPresetToString(preset)), std::string("balanced"));

    NUDDC_EXPECT_TRUE(ParseTuningPreset("low-latency", preset));
    NUDDC_EXPECT_EQ(preset, TuningPreset::LowLatency);
    NUDDC_EXPECT_EQ(std::string(TuningPresetToString(preset)), std::string("low-latency"));

    NUDDC_EXPECT_TRUE(ParseTuningPreset("compat", preset));
    NUDDC_EXPECT_EQ(preset, TuningPreset::Compat);
    NUDDC_EXPECT_EQ(std::string(TuningPresetToString(preset)), std::string("compat"));

    NUDDC_EXPECT_TRUE(ParseTuningPreset("reference", preset));
    NUDDC_EXPECT_EQ(preset, TuningPreset::Compat);

    NUDDC_EXPECT_FALSE(ParseTuningPreset("v334-like", preset));
    NUDDC_EXPECT_FALSE(ParseTuningPreset("v334", preset));
    NUDDC_EXPECT_FALSE(ParseTuningPreset("unknown-preset", preset));

    NUDDC_TUNING_PARAMS uq48{};
    BuildPresetTuning(TuningPreset::UltraQuiet, 48000U, uq48);
    NUDDC_EXPECT_EQ(uq48.UrbMs, 16U);
    NUDDC_EXPECT_EQ(uq48.UrbQueueCount, 3U);
    NUDDC_EXPECT_EQ(uq48.FeedbackIirShiftK, 6U);
    NUDDC_EXPECT_EQ(uq48.DebugEp0PollMs, 0U);
    NUDDC_EXPECT_EQ(uq48.TargetAsioCpuIndex, NUDDC_DEFAULT_ASIO_CPU);
    NUDDC_EXPECT_EQ(uq48.ZeroCopyMode, 1U);
    NUDDC_EXPECT_EQ(uq48.FbPhaseAlign, 1U);
    NUDDC_EXPECT_EQ(uq48.FeedbackFilterMode, static_cast<uint32_t>(NUDDC_FB_FILTER_ULTRAPURE_2));
    NUDDC_EXPECT_EQ(uq48.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_SSE2_NT));
    NUDDC_EXPECT_EQ(uq48.TelemetryMode, static_cast<uint32_t>(NUDDC_TELEM_SILENT));
    NUDDC_EXPECT_EQ(uq48.RateChangePrerollMs, static_cast<uint16_t>(NUDDC_DEFAULT_PREROLL_MS));
    NUDDC_EXPECT_EQ(uq48.ExtFlags, static_cast<uint16_t>(NUDDC_EXT_REQ_DEFAULT_MASK));

    /* UltraQuiet keeps requested 16ms / k=6 even when invoked at 384 kHz (kernel clamps Effective*) */
    NUDDC_TUNING_PARAMS uq384{};
    BuildPresetTuning(TuningPreset::UltraQuiet, 384000U, uq384);
    NUDDC_EXPECT_EQ(uq384.UrbMs, 16U);
    NUDDC_EXPECT_EQ(uq384.FeedbackIirShiftK, 6U);
    NUDDC_EXPECT_EQ(uq384.TargetAsioCpuIndex, NUDDC_DEFAULT_ASIO_CPU);

    NUDDC_TUNING_PARAMS bal{}, ll{}, compat{};
    BuildPresetTuning(TuningPreset::Balanced, 48000U, bal);
    BuildPresetTuning(TuningPreset::LowLatency, 48000U, ll);
    BuildPresetTuning(TuningPreset::Compat, 48000U, compat);
    NUDDC_EXPECT_EQ(bal.TargetAsioCpuIndex, NUDDC_DEFAULT_ASIO_CPU);
    NUDDC_EXPECT_EQ(bal.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_SSE2));
    NUDDC_EXPECT_EQ(ll.TargetAsioCpuIndex, NUDDC_DEFAULT_ASIO_CPU);
    NUDDC_EXPECT_EQ(ll.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_AVX2));
    NUDDC_EXPECT_EQ(compat.TargetAsioCpuIndex, NUDDC_DEFAULT_ASIO_CPU);
    NUDDC_EXPECT_EQ(compat.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_AVX2));
    NUDDC_EXPECT_EQ(compat.StartMode, static_cast<uint32_t>(NUDDC_START_ASAP));
    NUDDC_EXPECT_EQ(compat.ZeroCopyMode, 0U);
    NUDDC_EXPECT_EQ(compat.ExtFlags, 0U);
    NUDDC_EXPECT_EQ(compat.RateChangePrerollMs, 0U);

    NUDDC_EXPECT_EQ(PresetRecommendedBufferFrames(TuningPreset::UltraQuiet), 0U);
    NUDDC_EXPECT_EQ(PresetRecommendedBufferFrames(TuningPreset::LowLatency), 256U);
    NUDDC_EXPECT_EQ(PresetRecommendedBufferFrames(TuningPreset::Compat), 1024U);
}

NUDDC_TEST(ParseTuneArgsFullCoverageAndGuards) {
    NUDDC_TUNING_PARAMS p{};
    BuildPresetTuning(TuningPreset::UltraQuiet, 48000U, p);
    bool modified = false;
    bool asioOnly = false;
    std::string err;

    const char* validArgs[] = {
        "--urb", "16",
        "--queue", "4",
        "--zerocopy", "1",
        "--fb-urb", "auto",
        "--fb-align", "1",
        "--fb-filter", "ultra-pure",
        "--fb-sparse", "1",
        "--chained-mdl", "1",
        "--ppm-cache", "0",
        "--preroll", "80",
        "--pacing", "ds",
        "--capture", "6",
        "--k", "7",
        "--start", "explicit",
        "--margin", "8",
        "--asio-cpu", "default",
        "--simd", "sse2-nt",
        "--telem", "0"
    };
    NUDDC_EXPECT_TRUE(ParseTuneArgs(
        static_cast<int>(sizeof(validArgs) / sizeof(validArgs[0])),
        validArgs, p, modified, asioOnly, err));
    NUDDC_EXPECT_TRUE(modified);
    NUDDC_EXPECT_TRUE(asioOnly);
    NUDDC_EXPECT_EQ(p.UrbMs, 16U);
    NUDDC_EXPECT_EQ(p.UrbQueueCount, 4U);
    NUDDC_EXPECT_EQ(p.FbUrbMs, NUDDC_FB_URB_MS_AUTO);
    NUDDC_EXPECT_EQ(p.FeedbackCaptureFrames, 6U);
    NUDDC_EXPECT_EQ(p.FeedbackIirShiftK, 7U);
    NUDDC_EXPECT_EQ(p.StartMarginFrames, 8U);
    NUDDC_EXPECT_EQ(p.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_SSE2_NT));
    NUDDC_EXPECT_EQ(p.RateChangePrerollMs, static_cast<uint16_t>(80U));
    NUDDC_EXPECT_NE((p.ExtFlags & NUDDC_EXT_REQ_PREROLL_EXPLICIT), 0U);
    NUDDC_EXPECT_EQ((p.ExtFlags & NUDDC_EXT_REQ_PPM_CACHE), 0U);
    NUDDC_EXPECT_EQ(p.TargetAsioCpuIndex, NUDDC_CPU_UNCHANGED);

    /* --asio-cpu keep / unchanged preserve existing pin; auto / default reset to NUDDC_CPU_UNCHANGED */
    {
        const uint32_t pinnedCpu = (GetMaxAsioCpuIndex() >= 4U) ? 4U : GetMaxAsioCpuIndex();
        const std::string pinnedStr = std::to_string(pinnedCpu);
        const char* pinArgs[] = { "--asio-cpu", pinnedStr.c_str() };
        NUDDC_EXPECT_TRUE(ParseTuneArgs(2, pinArgs, p, modified, asioOnly, err));
        NUDDC_EXPECT_EQ(p.TargetAsioCpuIndex, pinnedCpu);

        const char* keepArgs[] = { "--asio-cpu", "keep" };
        NUDDC_EXPECT_TRUE(ParseTuneArgs(2, keepArgs, p, modified, asioOnly, err));
        NUDDC_EXPECT_TRUE(asioOnly);
        NUDDC_EXPECT_EQ(p.TargetAsioCpuIndex, pinnedCpu);

        const char* unchangedArgs[] = { "--asio-cpu", "unchanged" };
        NUDDC_EXPECT_TRUE(ParseTuneArgs(2, unchangedArgs, p, modified, asioOnly, err));
        NUDDC_EXPECT_EQ(p.TargetAsioCpuIndex, pinnedCpu);

        const char* autoArgs[] = { "--asio-cpu", "auto" };
        NUDDC_EXPECT_TRUE(ParseTuneArgs(2, autoArgs, p, modified, asioOnly, err));
        NUDDC_EXPECT_TRUE(asioOnly);
        NUDDC_EXPECT_EQ(p.TargetAsioCpuIndex, NUDDC_CPU_UNCHANGED);

        p.TargetAsioCpuIndex = pinnedCpu;
        const char* defArgs[] = { "--asio-cpu", "default" };
        NUDDC_EXPECT_TRUE(ParseTuneArgs(2, defArgs, p, modified, asioOnly, err));
        NUDDC_EXPECT_EQ(p.TargetAsioCpuIndex, NUDDC_CPU_UNCHANGED);
    }

    /* --simd no-simd / scalar / 3 aliases resolve to NUDDC_SIMD_NOSIMD (ASIO-only) */
    const char* noSimdArgs[] = { "--simd", "no-simd" };
    NUDDC_EXPECT_TRUE(ParseTuneArgs(2, noSimdArgs, p, modified, asioOnly, err));
    NUDDC_EXPECT_TRUE(asioOnly);
    NUDDC_EXPECT_EQ(p.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_NOSIMD));
    const char* scalarArgs[] = { "--simd", "scalar" };
    NUDDC_EXPECT_TRUE(ParseTuneArgs(2, scalarArgs, p, modified, asioOnly, err));
    NUDDC_EXPECT_EQ(p.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_NOSIMD));

    /* Non-preroll invocation clears transient NUDDC_EXT_REQ_PREROLL_EXPLICIT bit */
    const char* nonPrerollArgs[] = { "--urb", "8" };
    NUDDC_EXPECT_TRUE(ParseTuneArgs(2, nonPrerollArgs, p, modified, asioOnly, err));
    NUDDC_EXPECT_FALSE(asioOnly);
    NUDDC_EXPECT_EQ((p.ExtFlags & NUDDC_EXT_REQ_PREROLL_EXPLICIT), 0U);

    /* --ep0-poll 0 remains benign no-op, while non-zero is cleanly rejected */
    const char* ep0Zero[] = { "--ep0-poll", "0" };
    NUDDC_EXPECT_TRUE(ParseTuneArgs(2, ep0Zero, p, modified, asioOnly, err));
    NUDDC_EXPECT_EQ(p.DebugEp0PollMs, 0U);

    const char* ep0Bad[] = { "--ep0-poll", "100" };
    NUDDC_EXPECT_FALSE(ParseTuneArgs(2, ep0Bad, p, modified, asioOnly, err));

    const char* badUrb[] = { "--urb", "32" };
    NUDDC_EXPECT_FALSE(ParseTuneArgs(2, badUrb, p, modified, asioOnly, err));

    const char* badOpt[] = { "--nonexistent", "1" };
    NUDDC_EXPECT_FALSE(ParseTuneArgs(2, badOpt, p, modified, asioOnly, err));
}

NUDDC_TEST(FormattingHelpersAndDisconnectClassification) {
    NUDDC_EXPECT_EQ(std::string(StreamStateToString(NUDDC_STATE_RUNNING)), std::string("RUNNING"));
    NUDDC_EXPECT_EQ(std::string(StreamOwnerToString(NUDDC_OWNER_ASIO)), std::string("ASIO"));
    NUDDC_EXPECT_EQ(std::string(StreamOwnerToString(NUDDC_OWNER_WASAPI)), std::string("WASAPI"));
    NUDDC_EXPECT_EQ(std::string(FormatTagToString(NUDDC_FMT_PCM_S32LE)), std::string("PCM_S32LE"));
    NUDDC_EXPECT_EQ(std::string(SimdModeToString(NUDDC_SIMD_SSE2_NT)), std::string("sse2-nt"));
    NUDDC_EXPECT_EQ(std::string(SimdModeToString(NUDDC_SIMD_NOSIMD)), std::string("no-simd"));
    NUDDC_EXPECT_EQ(std::string(TelemetryModeToString(NUDDC_TELEM_SILENT)), std::string("0 (Silent)"));

    NUDDC_EXPECT_EQ(ClampedFlagsToString(0U), std::string("none"));
    NUDDC_EXPECT_EQ(
        ClampedFlagsToString(NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_PREROLL_MS),
        std::string("UrbMs|PrerollMs"));
    NUDDC_EXPECT_EQ(
        ClampedFlagsToString(NUDDC_CLAMP_PACING_MODE | NUDDC_CLAMP_ZERO_COPY),
        std::string("PACING|ZERO_COPY"));

    NUDDC_EXPECT_EQ(
        ContiguousDmaFlagsToString(NUDDC_DMA_FLAG_OUT_BELOW_4GB | NUDDC_DMA_FLAG_FB_BELOW_4GB),
        std::string("Out<4GB|Fb<4GB"));

    const uint16_t extAll = static_cast<uint16_t>(
        NUDDC_EXT_REQ_DEFAULT_MASK |
        NUDDC_EXT_STAT_FB_SPARSE_ACTIVE |
        NUDDC_EXT_STAT_CHAINED_MDL_ACTIVE |
        NUDDC_EXT_STAT_PPM_CACHE_HIT);
    NUDDC_EXPECT_EQ(
        ExtFlagsToString(extAll),
        std::string("FbSparse=ON, ChainedMdl=ON, PpmCache=HIT"));

    NUDDC_EXPECT_EQ(SupportedRatesToString(NUDDC_RATE_BIT_44100 | NUDDC_RATE_BIT_48000),
                    std::string("44.1k, 48k"));
    NUDDC_EXPECT_NEAR(Fixed16_16ToDouble(6U << 16), 6.0, 1e-12);
    NUDDC_EXPECT_NEAR(Fixed32_32ToDouble(6ULL << 32), 6.0, 1e-12);
    NUDDC_EXPECT_EQ(FormatPpmTag(6.0, 48000U), std::string("(0.0 ppm)"));
    NUDDC_EXPECT_EQ(FormatPpmTag(0.0, 0U), std::string("(N/A)"));

    NUDDC_EXPECT_TRUE(NuddcClient::IsDeviceDisconnectError(ERROR_DEVICE_NOT_CONNECTED));
    NUDDC_EXPECT_TRUE(NuddcClient::IsDeviceDisconnectError(ERROR_GEN_FAILURE));
    NUDDC_EXPECT_FALSE(NuddcClient::IsDeviceDisconnectError(ERROR_ACCESS_DENIED));
}

NUDDC_TEST(CooperativeCleanupGuardBlocksCloseUntilLeave) {
    ResetCancelStateForTest();
    std::atomic<bool> waiterDone{false};

    EnterCleanupGuard();
    std::thread closeWaiter([&]() {
        WaitForCleanupGuard(2000U);
        waiterDone.store(true, std::memory_order_release);
    });

    Sleep(30U);
    NUDDC_EXPECT_FALSE(waiterDone.load(std::memory_order_acquire));
    LeaveCleanupGuard();

    closeWaiter.join();
    NUDDC_EXPECT_TRUE(waiterDone.load(std::memory_order_acquire));
    NUDDC_EXPECT_TRUE(GetMaxAsioCpuIndex() < 64U);
}

NUDDC_TEST(ParsePresetArgsAndKeepTelemetryFlag) {
    TuningPreset preset = TuningPreset::Balanced;
    bool saveBuffer = true;
    bool keepTelemetry = true;
    std::string err;

    /* 1. Default invocation without --keep-telemetry stays backward-compatible */
    {
        const char* args[] = { "ultra-quiet" };
        NUDDC_EXPECT_TRUE(ParsePresetArgs(1, args, preset, saveBuffer, keepTelemetry, err));
        NUDDC_EXPECT_EQ(preset, TuningPreset::UltraQuiet);
        NUDDC_EXPECT_FALSE(saveBuffer);
        NUDDC_EXPECT_FALSE(keepTelemetry);

        NUDDC_TUNING_PARAMS req{};
        BuildPresetTuning(preset, 48000U, req);
        NUDDC_EXPECT_EQ(req.TelemetryMode, static_cast<uint32_t>(NUDDC_TELEM_SILENT));
    }

    /* 2. --keep-telemetry alone preserves current kernel TelemetryMode */
    {
        const char* args[] = { "balanced", "--keep-telemetry" };
        NUDDC_EXPECT_TRUE(ParsePresetArgs(2, args, preset, saveBuffer, keepTelemetry, err));
        NUDDC_EXPECT_EQ(preset, TuningPreset::Balanced);
        NUDDC_EXPECT_FALSE(saveBuffer);
        NUDDC_EXPECT_TRUE(keepTelemetry);

        NUDDC_TUNING_PARAMS req{};
        BuildPresetTuning(preset, 96000U, req);
        if (keepTelemetry) {
            req.TelemetryMode = NUDDC_TELEM_FULL;
        }
        NUDDC_EXPECT_EQ(req.TelemetryMode, static_cast<uint32_t>(NUDDC_TELEM_FULL));
    }

    /* 3. --save-buffer + --keep-telemetry accepted in any order */
    {
        const char* argsA[] = { "low-latency", "--save-buffer", "--keep-telemetry" };
        NUDDC_EXPECT_TRUE(ParsePresetArgs(3, argsA, preset, saveBuffer, keepTelemetry, err));
        NUDDC_EXPECT_EQ(preset, TuningPreset::LowLatency);
        NUDDC_EXPECT_TRUE(saveBuffer);
        NUDDC_EXPECT_TRUE(keepTelemetry);

        const char* argsB[] = { "--keep-telemetry", "compat", "--save-buffer" };
        NUDDC_EXPECT_TRUE(ParsePresetArgs(3, argsB, preset, saveBuffer, keepTelemetry, err));
        NUDDC_EXPECT_EQ(preset, TuningPreset::Compat);
        NUDDC_EXPECT_TRUE(saveBuffer);
        NUDDC_EXPECT_TRUE(keepTelemetry);
    }

    /* 4. Invalid / missing arguments cleanly rejected */
    {
        NUDDC_EXPECT_FALSE(ParsePresetArgs(0, nullptr, preset, saveBuffer, keepTelemetry, err));

        const char* flagOnly[] = { "--keep-telemetry" };
        NUDDC_EXPECT_FALSE(ParsePresetArgs(1, flagOnly, preset, saveBuffer, keepTelemetry, err));

        const char* unknownOpt[] = { "ultra-quiet", "--keep-telem" };
        NUDDC_EXPECT_FALSE(ParsePresetArgs(2, unknownOpt, preset, saveBuffer, keepTelemetry, err));

        const char* badPreset[] = { "not-a-preset", "--keep-telemetry" };
        NUDDC_EXPECT_FALSE(ParsePresetArgs(2, badPreset, preset, saveBuffer, keepTelemetry, err));

        const char* extraArg[] = { "balanced", "low-latency" };
        NUDDC_EXPECT_FALSE(ParsePresetArgs(2, extraArg, preset, saveBuffer, keepTelemetry, err));
    }

    /* 5. BuildLivePresetRequest preserves user's explicit ASIO CPU pin (and auto default) across preset switches */
    {
        NUDDC_TUNING_PARAMS curAuto{};
        BuildPresetTuning(TuningPreset::Balanced, 48000U, curAuto);
        NUDDC_EXPECT_EQ(curAuto.TargetAsioCpuIndex, NUDDC_CPU_UNCHANGED);

        NUDDC_TUNING_PARAMS reqAuto{};
        BuildLivePresetRequest(TuningPreset::UltraQuiet, 48000U, curAuto, false, reqAuto);
        NUDDC_EXPECT_EQ(reqAuto.TargetAsioCpuIndex, NUDDC_CPU_UNCHANGED);
        NUDDC_EXPECT_NE((reqAuto.ExtFlags & NUDDC_EXT_REQ_PREROLL_EXPLICIT), 0U);
        NUDDC_EXPECT_EQ(reqAuto.TelemetryMode, static_cast<uint32_t>(NUDDC_TELEM_SILENT));

        NUDDC_TUNING_PARAMS curPinned = curAuto;
        curPinned.TargetAsioCpuIndex = 5U;
        curPinned.TelemetryMode = NUDDC_TELEM_FULL;
        NUDDC_TUNING_PARAMS reqKeepPin{};
        BuildLivePresetRequest(TuningPreset::UltraQuiet, 48000U, curPinned, false, reqKeepPin);
        NUDDC_EXPECT_EQ(reqKeepPin.TargetAsioCpuIndex, 5U);
        NUDDC_EXPECT_EQ(reqKeepPin.TelemetryMode, static_cast<uint32_t>(NUDDC_TELEM_SILENT));

        NUDDC_TUNING_PARAMS reqKeepBoth{};
        BuildLivePresetRequest(TuningPreset::Balanced, 96000U, curPinned, true, reqKeepBoth);
        NUDDC_EXPECT_EQ(reqKeepBoth.TargetAsioCpuIndex, 5U);
        NUDDC_EXPECT_EQ(reqKeepBoth.TelemetryMode, static_cast<uint32_t>(NUDDC_TELEM_FULL));
    }
}

NUDDC_TEST(V19SimdNoSimdNtBatchAndHarmonicBufferCli) {
    /* 1. All 4 presets strictly set Batch=1x and reserved bits 4..5 = 0 */
    const TuningPreset allPresets[] = {
        TuningPreset::UltraQuiet,
        TuningPreset::Balanced,
        TuningPreset::LowLatency,
        TuningPreset::Compat
    };
    for (TuningPreset pr : allPresets) {
        NUDDC_TUNING_PARAMS tp{};
        BuildPresetTuning(pr, 48000U, tp);
        NUDDC_EXPECT_EQ((tp.ExtFlags & 0x0030U), 0U);
        NUDDC_EXPECT_EQ(NUDDC_EXT_GET_BATCH_CODE(tp.ExtFlags), static_cast<uint32_t>(NUDDC_ASIO_BATCH_1X));
    }

    /* 2. SimdModeToString / AsioBatchCodeToString exact contract */
    NUDDC_EXPECT_EQ(std::string(SimdModeToString(NUDDC_SIMD_NOSIMD_NT)), std::string("no-simd-nt"));
    NUDDC_EXPECT_EQ(std::string(AsioBatchCodeToString(NUDDC_ASIO_BATCH_1X)), std::string("1x"));
    NUDDC_EXPECT_EQ(std::string(AsioBatchCodeToString(NUDDC_ASIO_BATCH_2X)), std::string("2x"));
    NUDDC_EXPECT_EQ(std::string(AsioBatchCodeToString(NUDDC_ASIO_BATCH_4X)), std::string("4x"));
    NUDDC_EXPECT_EQ(std::string(AsioBatchCodeToString(NUDDC_ASIO_BATCH_8X)), std::string("8x"));

    /* 3. --simd no-simd-nt aliases */
    NUDDC_TUNING_PARAMS p{};
    BuildPresetTuning(TuningPreset::UltraQuiet, 48000U, p);
    bool modified = false;
    bool asioOnly = false;
    std::string err;

    const char* noSimdNtAliases[] = {
        "no-simd-nt", "nosimd-nt", "no_simd_nt", "0-simd-nt", "movnti", "4"
    };
    for (const char* alias : noSimdNtAliases) {
        p.AsioSimdMode = NUDDC_SIMD_SSE2;
        const char* args[] = { "--simd", alias };
        NUDDC_EXPECT_TRUE(ParseTuneArgs(2, args, p, modified, asioOnly, err));
        NUDDC_EXPECT_TRUE(modified);
        NUDDC_EXPECT_TRUE(asioOnly);
        NUDDC_EXPECT_EQ(p.AsioSimdMode, static_cast<uint32_t>(NUDDC_SIMD_NOSIMD_NT));
    }
    {
        const char* badSimd[] = { "--simd", "avx512" };
        NUDDC_EXPECT_FALSE(ParseTuneArgs(2, badSimd, p, modified, asioOnly, err));
    }

    /* 4. --batch 1|2|4|8 and 1x|2x|4x|8x parsing & invalid rejection */
    const struct { const char* arg; uint32_t expected; } kBatchCases[] = {
        { "1",  NUDDC_ASIO_BATCH_1X }, { "1x", NUDDC_ASIO_BATCH_1X },
        { "2",  NUDDC_ASIO_BATCH_2X }, { "2x", NUDDC_ASIO_BATCH_2X },
        { "4",  NUDDC_ASIO_BATCH_4X }, { "4x", NUDDC_ASIO_BATCH_4X },
        { "8",  NUDDC_ASIO_BATCH_8X }, { "8x", NUDDC_ASIO_BATCH_8X }
    };
    for (const auto& bc : kBatchCases) {
        const char* args[] = { "--batch", bc.arg };
        NUDDC_EXPECT_TRUE(ParseTuneArgs(2, args, p, modified, asioOnly, err));
        NUDDC_EXPECT_TRUE(modified);
        NUDDC_EXPECT_TRUE(asioOnly);
        NUDDC_EXPECT_EQ(NUDDC_EXT_GET_BATCH_CODE(p.ExtFlags), bc.expected);
    }
    for (const char* bad : { "0", "3", "6", "16", "auto" }) {
        const char* args[] = { "--batch", bad };
        NUDDC_EXPECT_FALSE(ParseTuneArgs(2, args, p, modified, asioOnly, err));
    }

    /* 5. Combined --batch + --fb-sparse preserves ExtFlags fields, and removed --nrzi-probe is rejected */
    {
        BuildPresetTuning(TuningPreset::UltraQuiet, 48000U, p);
        const char* args[] = { "--batch", "4x", "--fb-sparse", "1" };
        NUDDC_EXPECT_TRUE(ParseTuneArgs(4, args, p, modified, asioOnly, err));
        NUDDC_EXPECT_EQ(NUDDC_EXT_GET_BATCH_CODE(p.ExtFlags), static_cast<uint32_t>(NUDDC_ASIO_BATCH_4X));
        NUDDC_EXPECT_NE((p.ExtFlags & NUDDC_EXT_REQ_FB_SPARSE_1PKT), 0U);
        const std::string extStr = ExtFlagsToString(p.ExtFlags);
        NUDDC_EXPECT_TRUE(extStr.find("Batch=4x") != std::string::npos);

        const char* removedArg[] = { "--nrzi-probe", "off" };
        NUDDC_EXPECT_FALSE(ParseTuneArgs(2, removedArg, p, modified, asioOnly, err));
    }

    /* 6. Buffer --frames parsing & exact --show formatting contract */
    uint32_t parsedFrames = 999U;
    NUDDC_EXPECT_TRUE(ParseBufferFramesArg("auto", parsedFrames, err));
    NUDDC_EXPECT_EQ(parsedFrames, NUDDC_PREF_BUF_AUTO);
    NUDDC_EXPECT_TRUE(ParseBufferFramesArg("0", parsedFrames, err));
    NUDDC_EXPECT_EQ(parsedFrames, NUDDC_PREF_BUF_AUTO);

    NUDDC_EXPECT_TRUE(ParseBufferFramesArg("harmonic", parsedFrames, err));
    NUDDC_EXPECT_EQ(parsedFrames, NUDDC_PREF_BUF_HARMONIC);
    NUDDC_EXPECT_TRUE(ParseBufferFramesArg("1", parsedFrames, err));
    NUDDC_EXPECT_EQ(parsedFrames, NUDDC_PREF_BUF_HARMONIC);

    NUDDC_EXPECT_TRUE(ParseBufferFramesArg("harmonic-long", parsedFrames, err));
    NUDDC_EXPECT_EQ(parsedFrames, NUDDC_PREF_BUF_HARMONIC_LONG);
    NUDDC_EXPECT_TRUE(ParseBufferFramesArg("harmonic_long", parsedFrames, err));
    NUDDC_EXPECT_EQ(parsedFrames, NUDDC_PREF_BUF_HARMONIC_LONG);
    NUDDC_EXPECT_TRUE(ParseBufferFramesArg("2", parsedFrames, err));
    NUDDC_EXPECT_EQ(parsedFrames, NUDDC_PREF_BUF_HARMONIC_LONG);

    for (const char* validFixed : { "64", "72", "256", "1024", "3072", "3528", "6144", "7056", "8192" }) {
        NUDDC_EXPECT_TRUE(ParseBufferFramesArg(validFixed, parsedFrames, err));
        NUDDC_EXPECT_TRUE(IsValidPreferredBufferFrames(parsedFrames));
        NUDDC_EXPECT_EQ((parsedFrames % 8U), 0U);
    }
    for (const char* badFixed : { "3", "63", "65", "100", "3527", "8193", "8200", "invalid" }) {
        NUDDC_EXPECT_FALSE(ParseBufferFramesArg(badFixed, parsedFrames, err));
    }

    NUDDC_EXPECT_EQ(FormatBufferSetting(false, 0U), std::string("auto (1024 / 2048 / 4096)"));
    NUDDC_EXPECT_EQ(FormatBufferSetting(true, 0U),  std::string("auto (1024 / 2048 / 4096)"));
    NUDDC_EXPECT_EQ(FormatBufferSetting(true, 1U),  std::string("harmonic (3528 / 3072 / 7056)"));
    NUDDC_EXPECT_EQ(FormatBufferSetting(true, 2U),  std::string("harmonic-long (7056 / 6144)"));
    NUDDC_EXPECT_EQ(FormatBufferSetting(true, 3528U), std::string("3528 frames (fixed override)"));
    NUDDC_EXPECT_EQ(FormatBufferSetting(true, 7056U), std::string("7056 frames (fixed override)"));
}

NUDDC_TEST(V18EffectiveBatchSummaryHonestSnappingAndDawWarning) {
    /* 1. 1x reports plain "1x" */
    NUDDC_TUNING_PARAMS t{};
    BuildPresetTuning(TuningPreset::UltraQuiet, 48000U, t);
    t.EffectiveUrbMs = 16U;
    t.EffectiveQueueCount = 3U;
    NUDDC_EXPECT_EQ(FormatAsioBatchSummary(t, 48000U, false, 0U), std::string("1x"));

    /* 2. 48 kHz / Auto (1024) / 8x fits in 32768 compact ring -> no snap, shows playback-only DAW warning */
    t.ExtFlags = NUDDC_EXT_SET_BATCH_CODE(t.ExtFlags, NUDDC_ASIO_BATCH_8X);
    NUDDC_EXPECT_EQ(ComputeCompactAsioRingCapForCtl(48000U, 1024U, 1U), 32768U);
    NUDDC_EXPECT_EQ(ComputeEffectiveAsioBatchMultiplier(1024U, 16U, 48000U, 32768U, 3U, 8U), 8U);
    const std::string s48 = FormatAsioBatchSummary(t, 48000U, false, 0U);
    NUDDC_EXPECT_TRUE(s48.find("8x") == 0U);
    NUDDC_EXPECT_TRUE(s48.find("-> eff") == std::string::npos);
    NUDDC_EXPECT_TRUE(s48.find("playback-only") != std::string::npos);
    NUDDC_EXPECT_TRUE(s48.find("DAW not recommended") != std::string::npos);

    /* 3. 176.4 kHz / Harmonic (7056) / req 4x or 8x snaps cleanly to eff 2x */
    NUDDC_EXPECT_EQ(ResolvePreferredBufferFramesForRate(NUDDC_PREF_BUF_HARMONIC, 176400U), 7056U);
    NUDDC_EXPECT_EQ(ComputeCompactAsioRingCapForCtl(176400U, 7056U, 1U), 65536U);
    NUDDC_EXPECT_EQ(ComputeEffectiveAsioBatchMultiplier(7056U, 16U, 176400U, 65536U, 3U, 4U), 2U);
    NUDDC_EXPECT_EQ(ComputeEffectiveAsioBatchMultiplier(7056U, 16U, 176400U, 65536U, 3U, 8U), 2U);

    t.ExtFlags = NUDDC_EXT_SET_BATCH_CODE(t.ExtFlags, NUDDC_ASIO_BATCH_4X);
    const std::string s176_4 = FormatAsioBatchSummary(t, 176400U, true, NUDDC_PREF_BUF_HARMONIC);
    NUDDC_EXPECT_TRUE(s176_4.find("4x -> eff 2x") == 0U);
    NUDDC_EXPECT_TRUE(s176_4.find("DAW not recommended") != std::string::npos);

    t.ExtFlags = NUDDC_EXT_SET_BATCH_CODE(t.ExtFlags, NUDDC_ASIO_BATCH_8X);
    const std::string s176_8 = FormatAsioBatchSummary(t, 176400U, true, NUDDC_PREF_BUF_HARMONIC);
    NUDDC_EXPECT_TRUE(s176_8.find("8x -> eff 2x") == 0U);
    NUDDC_EXPECT_TRUE(s176_8.find("playback-only") != std::string::npos);
}

NUDDC_TEST(V20InfraPaceBlk16CliParsingAndPresetsUnchanged) {
    /* 1. PacingModeToString exact contract */
    NUDDC_EXPECT_EQ(std::string(PacingModeToString(NUDDC_PACING_DELTA_SIGMA_1ST)),
                    std::string("ds (DeltaSigma1st)"));
    NUDDC_EXPECT_EQ(std::string(PacingModeToString(NUDDC_PACING_SIMPLE_CHUNK)),
                    std::string("simple (SimpleChunk)"));
    NUDDC_EXPECT_EQ(std::string(PacingModeToString(NUDDC_PACING_INFRA_BLK16)),
                    std::string("blk16 (Infra-Pace Blk16)"));
    NUDDC_EXPECT_EQ(std::string(PacingModeToString(3U)), std::string("unknown"));

    /* 2. ParseTuneArgs --pacing blk16 / aliases / numeric 2 + invalid rejection */
    NUDDC_TUNING_PARAMS p{};
    BuildPresetTuning(TuningPreset::UltraQuiet, 44100U, p);
    bool modified = false;
    bool asioOnly = false;
    std::string err;

    const char* blk16Aliases[] = { "blk16", "BLK16", "infra-blk16", "infra_blk16", "2" };
    for (const char* alias : blk16Aliases) {
        p.PacingMode = NUDDC_PACING_DELTA_SIGMA_1ST;
        const char* args[] = { "--pacing", alias };
        NUDDC_EXPECT_TRUE(ParseTuneArgs(2, args, p, modified, asioOnly, err));
        NUDDC_EXPECT_TRUE(modified);
        NUDDC_EXPECT_FALSE(asioOnly);
        NUDDC_EXPECT_EQ(p.PacingMode, static_cast<uint32_t>(NUDDC_PACING_INFRA_BLK16));
    }

    const char* simpleArgs[] = { "--pacing", "simple" };
    NUDDC_EXPECT_TRUE(ParseTuneArgs(2, simpleArgs, p, modified, asioOnly, err));
    NUDDC_EXPECT_EQ(p.PacingMode, static_cast<uint32_t>(NUDDC_PACING_SIMPLE_CHUNK));

    const char* dsArgs[] = { "--pacing", "ds" };
    NUDDC_EXPECT_TRUE(ParseTuneArgs(2, dsArgs, p, modified, asioOnly, err));
    NUDDC_EXPECT_EQ(p.PacingMode, static_cast<uint32_t>(NUDDC_PACING_DELTA_SIGMA_1ST));

    const char* badPacing[] = { "--pacing", "3" };
    NUDDC_EXPECT_FALSE(ParseTuneArgs(2, badPacing, p, modified, asioOnly, err));
    NUDDC_EXPECT_TRUE(err.find("'ds', 'simple', or 'blk16'") != std::string::npos);

    /* 3. Presets remain strictly opt-in (UltraQuiet/Balanced/LowLatency -> DS1, Compat -> SimpleChunk) */
    NUDDC_TUNING_PARAMS uq{}, bal{}, ll{}, compat{};
    BuildPresetTuning(TuningPreset::UltraQuiet, 44100U, uq);
    BuildPresetTuning(TuningPreset::Balanced, 44100U, bal);
    BuildPresetTuning(TuningPreset::LowLatency, 44100U, ll);
    BuildPresetTuning(TuningPreset::Compat, 44100U, compat);
    NUDDC_EXPECT_EQ(uq.PacingMode, static_cast<uint32_t>(NUDDC_PACING_DELTA_SIGMA_1ST));
    NUDDC_EXPECT_EQ(bal.PacingMode, static_cast<uint32_t>(NUDDC_PACING_DELTA_SIGMA_1ST));
    NUDDC_EXPECT_EQ(ll.PacingMode, static_cast<uint32_t>(NUDDC_PACING_DELTA_SIGMA_1ST));
    NUDDC_EXPECT_EQ(compat.PacingMode, static_cast<uint32_t>(NUDDC_PACING_SIMPLE_CHUNK));
}

NUDDC_TEST(V21StatusBitsAndSuspendedStateFormatting) {
    NUDDC_EXPECT_EQ(std::string(StreamStateToString(NUDDC_STATE_SUSPENDED)),
                    std::string("SUSPENDED"));

    const uint16_t extCrystalType2Lease = static_cast<uint16_t>(
        NUDDC_EXT_REQ_DEFAULT_MASK |
        NUDDC_EXT_STAT_FB_SPARSE_ACTIVE |
        NUDDC_EXT_STAT_CHAINED_MDL_ACTIVE |
        NUDDC_EXT_STAT_PPM_CACHE_HIT |
        NUDDC_EXT_STAT_CRYSTAL_LOCKED |
        NUDDC_EXT_STAT_TYPE2_ACTIVE |
        NUDDC_EXT_STAT_TELEM_LEASE_ACTIVE);
    NUDDC_EXPECT_EQ(
        ExtFlagsToString(extCrystalType2Lease),
        std::string("FbSparse=ON, ChainedMdl=ON, PpmCache=HIT, CrystalLock=LOCKED, Type2=ON, TelemLease=ON"));

    const uint16_t extLockOnly = static_cast<uint16_t>(
        NUDDC_EXT_REQ_DEFAULT_MASK | NUDDC_EXT_STAT_CRYSTAL_LOCKED);
    const std::string sLock = ExtFlagsToString(extLockOnly);
    NUDDC_EXPECT_TRUE(sLock.find("CrystalLock=LOCKED") != std::string::npos);
    NUDDC_EXPECT_TRUE(sLock.find("Type2=ON") == std::string::npos);
    NUDDC_EXPECT_TRUE(sLock.find("TelemLease=ON") == std::string::npos);

    /* Live IOCTL 0x808 FormatAsioBatchSummaryLive verification (exact ring headroom) */
    NUDDC_TUNING_PARAMS tLive{};
    BuildPresetTuning(TuningPreset::UltraQuiet, 44100U, tLive);
    tLive.EffectiveUrbMs = 16U;
    tLive.EffectiveQueueCount = 3U;
    tLive.ExtFlags = NUDDC_EXT_SET_BATCH_CODE(tLive.ExtFlags, NUDDC_ASIO_BATCH_8X);
    const std::string live3528 = FormatAsioBatchSummaryLive(tLive, 44100U, 3528U, 65536U);
    NUDDC_EXPECT_TRUE(live3528.find("8x (playback-only") != std::string::npos);
    const std::string live7056 = FormatAsioBatchSummaryLive(tLive, 44100U, 7056U, 65536U);
    NUDDC_EXPECT_TRUE(live7056.find("8x -> eff 2x") != std::string::npos);
    const std::string live3528Compact = FormatAsioBatchSummaryLive(tLive, 44100U, 3528U, 32768U);
    NUDDC_EXPECT_TRUE(live3528Compact.find("8x -> eff 2x") != std::string::npos);
}

NUDDC_TEST(DiagHelpersIoctlMatrixAndTelemetryClassification) {
    /* 1. 0x807 / 0x808 error matrix never claims 0x807 active when !leaseProbeOk */
    {
        const KernelIoctlProbeResult bothOk = ClassifyKernelIoctlProbes(
            true, ERROR_SUCCESS, "", true, ERROR_SUCCESS, "");
        NUDDC_EXPECT_EQ(bothOk.status, KernelIoctlProbeStatus::BothActive);
        NUDDC_EXPECT_TRUE(bothOk.ok);

        const KernelIoctlProbeResult legacy = ClassifyKernelIoctlProbes(
            false, ERROR_INVALID_FUNCTION, "invalid function", false, ERROR_INVALID_FUNCTION, "invalid function");
        NUDDC_EXPECT_EQ(legacy.status, KernelIoctlProbeStatus::LegacyPreV21);
        NUDDC_EXPECT_FALSE(legacy.ok);
        NUDDC_EXPECT_TRUE(legacy.message.find("0x807) active") == std::string::npos);

        const KernelIoctlProbeResult onlyLease = ClassifyKernelIoctlProbes(
            true, ERROR_SUCCESS, "", false, ERROR_INVALID_FUNCTION, "invalid function");
        NUDDC_EXPECT_EQ(onlyLease.status, KernelIoctlProbeStatus::OnlyLeaseActive);
        NUDDC_EXPECT_FALSE(onlyLease.ok);
        NUDDC_EXPECT_TRUE(onlyLease.message.find("0x807) active") != std::string::npos);
        NUDDC_EXPECT_TRUE(onlyLease.message.find("0x808") != std::string::npos);

        /* Regression: !leaseProbeOk (non-INVALID_FUNCTION) && !hasAsioInfo MUST NOT claim 0x807 active */
        const KernelIoctlProbeResult bothFail = ClassifyKernelIoctlProbes(
            false, ERROR_ACCESS_DENIED, "access denied", false, ERROR_GEN_FAILURE, "gen failure");
        NUDDC_EXPECT_EQ(bothFail.status, KernelIoctlProbeStatus::BothFailed);
        NUDDC_EXPECT_FALSE(bothFail.ok);
        NUDDC_EXPECT_TRUE(bothFail.message.find("0x807) active") == std::string::npos);
        NUDDC_EXPECT_TRUE(bothFail.message.find("0x807 active") == std::string::npos);
        NUDDC_EXPECT_TRUE(bothFail.message.find("access denied") != std::string::npos);
        NUDDC_EXPECT_TRUE(bothFail.message.find("gen failure") != std::string::npos);

        const KernelIoctlProbeResult leaseErrOnly = ClassifyKernelIoctlProbes(
            false, ERROR_GEN_FAILURE, "gen failure", true, ERROR_SUCCESS, "");
        NUDDC_EXPECT_EQ(leaseErrOnly.status, KernelIoctlProbeStatus::LeaseProbeErrorOnly);
        NUDDC_EXPECT_FALSE(leaseErrOnly.ok);
        NUDDC_EXPECT_TRUE(leaseErrOnly.message.find("0x807) active") == std::string::npos);
        NUDDC_EXPECT_TRUE(leaseErrOnly.message.find("0x807 active") == std::string::npos);
        NUDDC_EXPECT_TRUE(leaseErrOnly.message.find("0x808 active") != std::string::npos);
    }

    /* 2. TelemetryMode=1 classification separates intentional compat preset from accidental latch */
    {
        NUDDC_TUNING_PARAMS uq{};
        BuildPresetTuning(TuningPreset::UltraQuiet, 48000U, uq);
        const TelemetryModeDiagResult silentRes = ClassifyTelemetryModeDiag(uq);
        NUDDC_EXPECT_EQ(silentRes.status, TelemetryModeDiagStatus::SilentOrLeased);
        NUDDC_EXPECT_FALSE(silentRes.isWarn);
        NUDDC_EXPECT_FALSE(silentRes.isInfo);

        /* Latched TelemetryMode=1 on UltraQuiet with NO lease -> [WARN] */
        uq.TelemetryMode = NUDDC_TELEM_FULL;
        const TelemetryModeDiagResult latchedWarn = ClassifyTelemetryModeDiag(uq);
        NUDDC_EXPECT_EQ(latchedWarn.status, TelemetryModeDiagStatus::UnexpectedLatchedFull);
        NUDDC_EXPECT_TRUE(latchedWarn.isWarn);
        NUDDC_EXPECT_FALSE(latchedWarn.isInfo);

        /* TelemetryLease active suppresses warning even if TelemetryMode==1 */
        uq.ExtFlags = static_cast<uint16_t>(uq.ExtFlags | NUDDC_EXT_STAT_TELEM_LEASE_ACTIVE);
        const TelemetryModeDiagResult leasedRes = ClassifyTelemetryModeDiag(uq);
        NUDDC_EXPECT_EQ(leasedRes.status, TelemetryModeDiagStatus::SilentOrLeased);
        NUDDC_EXPECT_FALSE(leasedRes.isWarn);
        NUDDC_EXPECT_FALSE(leasedRes.isInfo);

        /* Intentional compat preset -> [INFO] (not [WARN]), even with live status/clamp bits */
        NUDDC_TUNING_PARAMS compat{};
        BuildPresetTuning(TuningPreset::Compat, 48000U, compat);
        compat.ExtFlags = static_cast<uint16_t>(
            NUDDC_EXT_REQ_PREROLL_EXPLICIT | NUDDC_EXT_STAT_CRYSTAL_LOCKED);
        compat.ClampedFlags = NUDDC_CLAMP_PREROLL_MS;
        NUDDC_EXPECT_TRUE(IsCompatPresetTuning(compat));
        const TelemetryModeDiagResult compatInfo = ClassifyTelemetryModeDiag(compat);
        NUDDC_EXPECT_EQ(compatInfo.status, TelemetryModeDiagStatus::IntentionalCompatPreset);
        NUDDC_EXPECT_FALSE(compatInfo.isWarn);
        NUDDC_EXPECT_TRUE(compatInfo.isInfo);
        NUDDC_EXPECT_TRUE(compatInfo.message.find("compat") != std::string::npos);

        /* Mutating a persisted tuning field out of compat restores [WARN] */
        NUDDC_TUNING_PARAMS modifiedCompat = compat;
        modifiedCompat.ZeroCopyMode = 1U;
        NUDDC_EXPECT_FALSE(IsCompatPresetTuning(modifiedCompat));
        const TelemetryModeDiagResult modWarn = ClassifyTelemetryModeDiag(modifiedCompat);
        NUDDC_EXPECT_EQ(modWarn.status, TelemetryModeDiagStatus::UnexpectedLatchedFull);
        NUDDC_EXPECT_TRUE(modWarn.isWarn);

        NUDDC_TUNING_PARAMS batchedCompat = compat;
        batchedCompat.ExtFlags = NUDDC_EXT_SET_BATCH_CODE(batchedCompat.ExtFlags, NUDDC_ASIO_BATCH_2X);
        NUDDC_EXPECT_FALSE(IsCompatPresetTuning(batchedCompat));
        const TelemetryModeDiagResult batchWarn = ClassifyTelemetryModeDiag(batchedCompat);
        NUDDC_EXPECT_EQ(batchWarn.status, TelemetryModeDiagStatus::UnexpectedLatchedFull);
        NUDDC_EXPECT_TRUE(batchWarn.isWarn);
    }
}

NUDDC_TEST(AuditFixes_ParseStatsArgsAndParserEdgeCases) {
    /* 1. ParseStatsArgs valid combinations & boundary values */
    {
        bool watch = true;
        uint32_t watchMs = 0U;
        bool reset = true;
        std::string err;

        NUDDC_EXPECT_TRUE(ParseStatsArgs(0, nullptr, watch, watchMs, reset, err));
        NUDDC_EXPECT_FALSE(watch);
        NUDDC_EXPECT_EQ(watchMs, 1000U);
        NUDDC_EXPECT_FALSE(reset);

        const char* watchDefault[] = { "--watch" };
        NUDDC_EXPECT_TRUE(ParseStatsArgs(1, watchDefault, watch, watchMs, reset, err));
        NUDDC_EXPECT_TRUE(watch);
        NUDDC_EXPECT_EQ(watchMs, 1000U);
        NUDDC_EXPECT_FALSE(reset);

        const char* watchMin[] = { "--watch", "50", "--reset" };
        NUDDC_EXPECT_TRUE(ParseStatsArgs(3, watchMin, watch, watchMs, reset, err));
        NUDDC_EXPECT_TRUE(watch);
        NUDDC_EXPECT_EQ(watchMs, 50U);
        NUDDC_EXPECT_TRUE(reset);

        const char* watchMax[] = { "--reset", "--watch", "60000" };
        NUDDC_EXPECT_TRUE(ParseStatsArgs(3, watchMax, watch, watchMs, reset, err));
        NUDDC_EXPECT_TRUE(watch);
        NUDDC_EXPECT_EQ(watchMs, 60000U);
        NUDDC_EXPECT_TRUE(reset);

        const char* watchThenReset[] = { "--watch", "--reset" };
        NUDDC_EXPECT_TRUE(ParseStatsArgs(2, watchThenReset, watch, watchMs, reset, err));
        NUDDC_EXPECT_TRUE(watch);
        NUDDC_EXPECT_EQ(watchMs, 1000U);
        NUDDC_EXPECT_TRUE(reset);

        /* Reject negative, out-of-range, overflow, trailing junk, unknown, and null inputs */
        NUDDC_EXPECT_FALSE(ParseStatsArgs(-1, nullptr, watch, watchMs, reset, err));
        NUDDC_EXPECT_FALSE(ParseStatsArgs(1, nullptr, watch, watchMs, reset, err));
        const char* nullElem[] = { nullptr };
        NUDDC_EXPECT_FALSE(ParseStatsArgs(1, nullElem, watch, watchMs, reset, err));
        const char* watchNullVal[] = { "--watch", nullptr };
        NUDDC_EXPECT_FALSE(ParseStatsArgs(2, watchNullVal, watch, watchMs, reset, err));
        for (const char* badMs : { "-100", "+500", " 500", "0", "49", "60001", "4294967296", "99999999999999999999", "500ms", "abc", "" }) {
            const char* args[] = { "--watch", badMs };
            NUDDC_EXPECT_FALSE(ParseStatsArgs(2, args, watch, watchMs, reset, err));
        }
        const char* badExtra[] = { "--watch", "500", "1000" };
        NUDDC_EXPECT_FALSE(ParseStatsArgs(3, badExtra, watch, watchMs, reset, err));
        const char* badOpt[] = { "--watch", "--bogus" };
        NUDDC_EXPECT_FALSE(ParseStatsArgs(2, badOpt, watch, watchMs, reset, err));
    }

    /* 2. ParseTuneArgs null guards, atomicity on failure, overflow/negative/junk rejection, and ExtFlags masking */
    {
        NUDDC_TUNING_PARAMS p{};
        BuildPresetTuning(TuningPreset::UltraQuiet, 48000U, p);
        p.ExtFlags = static_cast<uint16_t>(
            p.ExtFlags | NUDDC_EXT_STAT_CRYSTAL_LOCKED | NUDDC_EXT_STAT_TELEM_LEASE_ACTIVE);
        const NUDDC_TUNING_PARAMS snapshot = p;

        bool modified = true;
        bool asioOnly = true;
        std::string err;

        NUDDC_EXPECT_FALSE(ParseTuneArgs(-1, nullptr, p, modified, asioOnly, err));
        NUDDC_EXPECT_FALSE(ParseTuneArgs(1, nullptr, p, modified, asioOnly, err));
        const char* nullArg[] = { nullptr };
        NUDDC_EXPECT_FALSE(ParseTuneArgs(1, nullArg, p, modified, asioOnly, err));
        const char* missingVal[] = { "--urb" };
        NUDDC_EXPECT_FALSE(ParseTuneArgs(1, missingVal, p, modified, asioOnly, err));
        const char* nullVal[] = { "--urb", nullptr };
        NUDDC_EXPECT_FALSE(ParseTuneArgs(2, nullVal, p, modified, asioOnly, err));

        /* Atomicity: valid first option + invalid second option MUST leave inOutParams untouched */
        const char* partialFail[] = { "--urb", "4", "--queue", "99" };
        NUDDC_EXPECT_FALSE(ParseTuneArgs(4, partialFail, p, modified, asioOnly, err));
        NUDDC_EXPECT_FALSE(modified);
        NUDDC_EXPECT_FALSE(asioOnly);
        NUDDC_EXPECT_EQ(p.UrbMs, snapshot.UrbMs);
        NUDDC_EXPECT_EQ(p.UrbQueueCount, snapshot.UrbQueueCount);
        NUDDC_EXPECT_EQ(p.ExtFlags, snapshot.ExtFlags);

        /* Negative, overflow, and trailing-junk integer rejections across numeric flags */
        const char* badNums[] = { "-1", "+4", " 4", "4294967296", "99999999999999999999", "4ms", "" };
        for (const char* bad : badNums) {
            const char* aUrb[]     = { "--urb", bad };
            const char* aQueue[]   = { "--queue", bad };
            const char* aCap[]     = { "--capture", bad };
            const char* aK[]       = { "--k", bad };
            const char* aMargin[]  = { "--margin", bad };
            const char* aPreroll[] = { "--preroll", bad };
            const char* aCpu[]     = { "--asio-cpu", bad };
            const char* aFbUrb[]   = { "--fb-urb", bad };
            NUDDC_EXPECT_FALSE(ParseTuneArgs(2, aUrb, p, modified, asioOnly, err));
            NUDDC_EXPECT_FALSE(ParseTuneArgs(2, aQueue, p, modified, asioOnly, err));
            NUDDC_EXPECT_FALSE(ParseTuneArgs(2, aCap, p, modified, asioOnly, err));
            NUDDC_EXPECT_FALSE(ParseTuneArgs(2, aK, p, modified, asioOnly, err));
            NUDDC_EXPECT_FALSE(ParseTuneArgs(2, aMargin, p, modified, asioOnly, err));
            NUDDC_EXPECT_FALSE(ParseTuneArgs(2, aPreroll, p, modified, asioOnly, err));
            NUDDC_EXPECT_FALSE(ParseTuneArgs(2, aCpu, p, modified, asioOnly, err));
            NUDDC_EXPECT_FALSE(ParseTuneArgs(2, aFbUrb, p, modified, asioOnly, err));
        }

        /* High-byte read-only status bits are stripped cleanly even on non-ExtFlags tune options */
        const char* urbOnly[] = { "--urb", "8" };
        NUDDC_EXPECT_TRUE(ParseTuneArgs(2, urbOnly, p, modified, asioOnly, err));
        NUDDC_EXPECT_EQ(p.UrbMs, 8U);
        NUDDC_EXPECT_EQ((p.ExtFlags & NUDDC_EXT_STAT_MASK), 0U);
        NUDDC_EXPECT_EQ((p.ExtFlags & NUDDC_EXT_REQ_MASK), static_cast<uint16_t>(NUDDC_EXT_REQ_DEFAULT_MASK));
    }

    /* 3. ParseBufferFramesArg negative, overflow, trailing-junk, and null/empty guards */
    {
        uint32_t frames = 0U;
        std::string err;
        NUDDC_EXPECT_FALSE(ParseBufferFramesArg(nullptr, frames, err));
        for (const char* bad : { "", "-64", "+64", " 64", "64f", "4294967296", "99999999999999999999" }) {
            NUDDC_EXPECT_FALSE(ParseBufferFramesArg(bad, frames, err));
        }
    }
}

NUDDC_TEST(S1_CfgMgr32MultiSzAndDeviceIdParsers) {
    /* 1. Strict 1M-wchar (2 MiB) cap validation */
    NUDDC_EXPECT_EQ(kCmMaxListChars, 1048576UL);
    NUDDC_EXPECT_FALSE(IsCmListSizeValid(0UL));
    NUDDC_EXPECT_TRUE(IsCmListSizeValid(1UL));
    NUDDC_EXPECT_TRUE(IsCmListSizeValid(2UL));
    NUDDC_EXPECT_TRUE(IsCmListSizeValid(kCmMaxListChars));
    NUDDC_EXPECT_FALSE(IsCmListSizeValid(kCmMaxListChars + 1UL));
    NUDDC_EXPECT_FALSE(IsCmListSizeValid(0xFFFFFFFFUL));

    /* 2. Normal Multi-SZ interface list parsing & indexed selection */
    {
        const wchar_t multi[] =
            L"\\\\?\\usb#vid_20b1&pid_3066#0001#{6e3d7a41-9b12-4f8c-a310-20b130660001}\0"
            L"\\\\?\\usb#vid_20b1&pid_3066#0002#{6e3d7a41-9b12-4f8c-a310-20b130660001}\0";
        const size_t multiChars = sizeof(multi) / sizeof(multi[0]); /* includes trailing double NUL */

        std::vector<std::wstring> entries;
        NUDDC_EXPECT_TRUE(ParseMultiSzListW(multi, multiChars, entries));
        NUDDC_EXPECT_EQ(entries.size(), static_cast<size_t>(2U));
        NUDDC_EXPECT_TRUE(entries[0].find(L"#0001#") != std::wstring::npos);
        NUDDC_EXPECT_TRUE(entries[1].find(L"#0002#") != std::wstring::npos);

        std::wstring selected;
        NUDDC_EXPECT_TRUE(SelectMultiSzEntryW(multi, multiChars, 0U, selected));
        NUDDC_EXPECT_TRUE(selected == entries[0]);
        NUDDC_EXPECT_TRUE(SelectMultiSzEntryW(multi, multiChars, 1U, selected));
        NUDDC_EXPECT_TRUE(selected == entries[1]);
        NUDDC_EXPECT_FALSE(SelectMultiSzEntryW(multi, multiChars, 2U, selected));
        NUDDC_EXPECT_TRUE(selected.empty());
    }

    /* 3. Single-NUL, empty, and trailing-padding Multi-SZ handling */
    {
        const wchar_t singleNul[] = { L'A', L'B', L'\0' };
        std::vector<std::wstring> entries;
        NUDDC_EXPECT_TRUE(ParseMultiSzListW(singleNul, 3U, entries));
        NUDDC_EXPECT_EQ(entries.size(), static_cast<size_t>(1U));
        NUDDC_EXPECT_TRUE(entries[0] == std::wstring(L"AB"));

        const wchar_t emptyDoubleNul[2] = { L'\0', L'\0' };
        NUDDC_EXPECT_TRUE(ParseMultiSzListW(emptyDoubleNul, 2U, entries));
        NUDDC_EXPECT_TRUE(entries.empty());
        NUDDC_EXPECT_TRUE(ParseMultiSzListW(emptyDoubleNul, 1U, entries));
        NUDDC_EXPECT_TRUE(entries.empty());

        std::wstring selected = L"stale";
        NUDDC_EXPECT_FALSE(SelectMultiSzEntryW(emptyDoubleNul, 2U, 0U, selected));
        NUDDC_EXPECT_TRUE(selected.empty());

        /* Stops cleanly at double-NUL even if trailing garbage exists after it */
        const wchar_t trailingJunk[] = { L'X', L'\0', L'\0', L'Y', L'Z' };
        NUDDC_EXPECT_TRUE(ParseMultiSzListW(trailingJunk, 5U, entries));
        NUDDC_EXPECT_EQ(entries.size(), static_cast<size_t>(1U));
        NUDDC_EXPECT_TRUE(entries[0] == std::wstring(L"X"));
    }

    /* 4. Malformed / unterminated / null / oversized (1M-wchar cap) rejection */
    {
        std::vector<std::wstring> entries;
        std::wstring selected;

        NUDDC_EXPECT_FALSE(ParseMultiSzListW(nullptr, 4U, entries));
        NUDDC_EXPECT_FALSE(SelectMultiSzEntryW(nullptr, 4U, 0U, selected));

        const wchar_t okBuf[2] = { L'\0', L'\0' };
        NUDDC_EXPECT_FALSE(ParseMultiSzListW(okBuf, 0U, entries));
        NUDDC_EXPECT_FALSE(SelectMultiSzEntryW(okBuf, 0U, 0U, selected));

        /* Unterminated single entry */
        const wchar_t noNul[] = { L'U', L'S', L'B' };
        NUDDC_EXPECT_FALSE(ParseMultiSzListW(noNul, 3U, entries));
        NUDDC_EXPECT_TRUE(entries.empty());
        NUDDC_EXPECT_FALSE(SelectMultiSzEntryW(noNul, 3U, 0U, selected));

        /* Second entry unterminated -> ParseMultiSzListW fails atomically */
        const wchar_t secondNoNul[] = { L'A', L'\0', L'B', L'C' };
        NUDDC_EXPECT_FALSE(ParseMultiSzListW(secondNoNul, 4U, entries));
        NUDDC_EXPECT_TRUE(entries.empty());
        NUDDC_EXPECT_FALSE(SelectMultiSzEntryW(secondNoNul, 4U, 1U, selected));

        /* Strict 1M-wchar cap boundary: exact cap accepted, cap + 1 rejected */
        std::vector<wchar_t> capBuf(static_cast<size_t>(kCmMaxListChars), L'\0');
        capBuf[0] = L'O';
        capBuf[1] = L'K';
        capBuf[2] = L'\0';
        capBuf[3] = L'\0';
        NUDDC_EXPECT_TRUE(ParseMultiSzListW(capBuf.data(), capBuf.size(), entries));
        NUDDC_EXPECT_EQ(entries.size(), static_cast<size_t>(1U));
        NUDDC_EXPECT_TRUE(entries[0] == std::wstring(L"OK"));
        NUDDC_EXPECT_TRUE(SelectMultiSzEntryW(capBuf.data(), capBuf.size(), 0U, selected));
        NUDDC_EXPECT_TRUE(selected == std::wstring(L"OK"));

        NUDDC_EXPECT_FALSE(ParseMultiSzListW(capBuf.data(), static_cast<size_t>(kCmMaxListChars) + 1U, entries));
        NUDDC_EXPECT_FALSE(SelectMultiSzEntryW(capBuf.data(), static_cast<size_t>(kCmMaxListChars) + 1U, 0U, selected));
    }

    /* 5. USB Device-ID parent matcher & Multi-SZ collector (excludes &MI_ child interfaces) */
    {
        NUDDC_EXPECT_TRUE(IsNuDdcParentUsbDeviceIdW(L"USB\\VID_20B1&PID_3066\\0001"));
        NUDDC_EXPECT_TRUE(IsNuDdcParentUsbDeviceIdW(L"usb\\vid_20b1&pid_3066\\serial_abc"));
        NUDDC_EXPECT_FALSE(IsNuDdcParentUsbDeviceIdW(L"USB\\VID_20B1&PID_3066&MI_00\\7&1234&0&0000"));
        NUDDC_EXPECT_FALSE(IsNuDdcParentUsbDeviceIdW(L"usb\\vid_20b1&pid_3066&mi_01\\7&1234&0&0001"));
        NUDDC_EXPECT_FALSE(IsNuDdcParentUsbDeviceIdW(L"USB\\VID_046D&PID_C52B\\5&1234"));
        NUDDC_EXPECT_FALSE(IsNuDdcParentUsbDeviceIdW(L""));

        const wchar_t usbList[] =
            L"USB\\VID_046D&PID_C52B\\5&1111\0"
            L"USB\\VID_20B1&PID_3066&MI_00\\7&2222&0&0000\0"
            L"USB\\VID_20B1&PID_3066\\0001\0"
            L"usb\\vid_20b1&pid_3066\\0002\0";
        const size_t usbChars = sizeof(usbList) / sizeof(usbList[0]);

        std::vector<std::wstring> nuIds;
        NUDDC_EXPECT_TRUE(CollectNuDdcParentUsbDeviceIdsW(usbList, usbChars, nuIds));
        NUDDC_EXPECT_EQ(nuIds.size(), static_cast<size_t>(2U));
        NUDDC_EXPECT_TRUE(nuIds[0] == std::wstring(L"USB\\VID_20B1&PID_3066\\0001"));
        NUDDC_EXPECT_TRUE(nuIds[1] == std::wstring(L"usb\\vid_20b1&pid_3066\\0002"));

        NUDDC_EXPECT_FALSE(CollectNuDdcParentUsbDeviceIdsW(usbList, static_cast<size_t>(kCmMaxListChars) + 1U, nuIds));
        NUDDC_EXPECT_TRUE(nuIds.empty());
    }

    /* 6. Missing interface diagnosis formatting parity */
    {
        NUDDC_EXPECT_TRUE(
            FormatMissingInterfaceDiagnosis(1U, false, "").find("device index 1") != std::string::npos);
        NUDDC_EXPECT_TRUE(
            FormatMissingInterfaceDiagnosis(0U, false, "").find("is not connected") != std::string::npos);
        NUDDC_EXPECT_TRUE(
            FormatMissingInterfaceDiagnosis(0U, true, "xmosusbaudio_u20").find("vendor/OEM") != std::string::npos);
        NUDDC_EXPECT_TRUE(
            FormatMissingInterfaceDiagnosis(0U, true, "tusbaudio").find("vendor/OEM") != std::string::npos);
        NUDDC_EXPECT_TRUE(
            FormatMissingInterfaceDiagnosis(0U, true, "usbaudio2").find("Windows inbox") != std::string::npos);
        NUDDC_EXPECT_TRUE(
            FormatMissingInterfaceDiagnosis(0U, true, "nuddc_drv").find("not active") != std::string::npos);
        NUDDC_EXPECT_TRUE(
            FormatMissingInterfaceDiagnosis(0U, true, "").find("Service=none") != std::string::npos);
    }

    /* 7. Read-only host smoke check for cfgmgr32 USB enumeration */
    {
        std::vector<wchar_t> liveMultiSz;
        ULONG liveChars = 0UL;
        if (EnumeratePresentUsbDeviceIdsW(liveMultiSz, liveChars)) {
            NUDDC_EXPECT_TRUE(IsCmListSizeValid(liveChars));
            NUDDC_EXPECT_GE(liveMultiSz.size(), static_cast<size_t>(liveChars) + 2U);
            NUDDC_EXPECT_EQ(static_cast<uint16_t>(liveMultiSz[static_cast<size_t>(liveChars)]), static_cast<uint16_t>(0U));
            NUDDC_EXPECT_EQ(static_cast<uint16_t>(liveMultiSz[static_cast<size_t>(liveChars) + 1U]), static_cast<uint16_t>(0U));
        }
    }
}

NUDDC_TEST(RT6_QueryDosDevice2PassAndInsertSortedUniqueU64) {
    /* 1. [C2] InsertSortedUniqueU64 dedup, sorted insertion, and strict capacity guard */
    {
        uint64_t arr[4]{};
        size_t cnt = 0U;
        NUDDC_EXPECT_TRUE(InsertSortedUniqueU64(arr, cnt, 4U, 30ULL));
        NUDDC_EXPECT_TRUE(InsertSortedUniqueU64(arr, cnt, 4U, 10ULL));
        NUDDC_EXPECT_FALSE(InsertSortedUniqueU64(arr, cnt, 4U, 30ULL));
        NUDDC_EXPECT_TRUE(InsertSortedUniqueU64(arr, cnt, 4U, 20ULL));
        NUDDC_EXPECT_TRUE(InsertSortedUniqueU64(arr, cnt, 4U, 40ULL));
        NUDDC_EXPECT_FALSE(InsertSortedUniqueU64(arr, cnt, 4U, 50ULL)); /* full cap */
        NUDDC_EXPECT_EQ(cnt, static_cast<size_t>(4U));
        NUDDC_EXPECT_EQ(arr[0], 10ULL);
        NUDDC_EXPECT_EQ(arr[1], 20ULL);
        NUDDC_EXPECT_EQ(arr[2], 30ULL);
        NUDDC_EXPECT_EQ(arr[3], 40ULL);
    }

    /* 2. [RT6-1] QueryDosDeviceW 2-pass scanner & access conflict classification */
    {
        NUDDC_EXPECT_TRUE(IsNuddcAccessConflictError(ERROR_SHARING_VIOLATION));
        NUDDC_EXPECT_TRUE(IsNuddcAccessConflictError(ERROR_BUSY));
        NUDDC_EXPECT_TRUE(IsNuddcAccessConflictError(ERROR_ACCESS_DENIED));
        NUDDC_EXPECT_FALSE(IsNuddcAccessConflictError(ERROR_FILE_NOT_FOUND));

        const wchar_t dosList[] =
            L"C:\0"
            L"USB#VID_1234&PID_5678#fallback#{6e3d7a41-9b12-4f8c-a310-20b130660001}\0"
            L"usb#vid_20b1&pid_3066#0001#{6e3d7a41-9b12-4f8c-a310-20b130660001}\0";
        const size_t chars = sizeof(dosList) / sizeof(dosList[0]);
        std::wstring outPath;

        NUDDC_EXPECT_TRUE(SelectNuddcDosDeviceFromQueryBufferW(dosList, chars, chars, 0U, outPath));
        NUDDC_EXPECT_TRUE(outPath == std::wstring(L"\\\\?\\usb#vid_20b1&pid_3066#0001#{6e3d7a41-9b12-4f8c-a310-20b130660001}"));

        NUDDC_EXPECT_TRUE(SelectNuddcDosDeviceFromQueryBufferW(dosList, chars, chars, 1U, outPath));
        NUDDC_EXPECT_TRUE(outPath == std::wstring(L"\\\\?\\USB#VID_1234&PID_5678#fallback#{6e3d7a41-9b12-4f8c-a310-20b130660001}"));

        NUDDC_EXPECT_FALSE(SelectNuddcDosDeviceFromQueryBufferW(dosList, chars + 500U, chars, 2U, outPath));
        NUDDC_EXPECT_TRUE(SelectNuddcDosDeviceFromQueryBufferW(dosList, chars + 500U, chars, 0U, outPath));
    }
}

NUDDC_TEST(V127_HighRate8msRingCapAndClassifyTuningClampsDiag) {
    /* 1. UltraQuiet always requests 16 ms / K=6 across all rates (zero sticky degradation) */
    const uint32_t allRates[] = { 44100U, 48000U, 192000U, 352800U, 384000U, 705600U, 768000U };
    for (uint32_t r : allRates) {
        NUDDC_TUNING_PARAMS uq{};
        BuildPresetTuning(TuningPreset::UltraQuiet, r, uq);
        NUDDC_EXPECT_EQ(uq.UrbMs, 16U);
        NUDDC_EXPECT_EQ(uq.UrbQueueCount, 3U);
        NUDDC_EXPECT_EQ(uq.FeedbackIirShiftK, 6U);
    }

    /* 2. ComputeCompactAsioRingCapForCtl matches kernel 8 ms headroom at 352.8/384 kHz */
    NUDDC_EXPECT_EQ(ComputeCompactAsioRingCapForCtl(352800U,  256U, 1U), 32768U);
    NUDDC_EXPECT_EQ(ComputeCompactAsioRingCapForCtl(384000U,  256U, 1U), 32768U);
    NUDDC_EXPECT_EQ(ComputeCompactAsioRingCapForCtl(352800U,  512U, 1U), 32768U);
    NUDDC_EXPECT_EQ(ComputeCompactAsioRingCapForCtl(384000U,  512U, 1U), 65536U);
    NUDDC_EXPECT_EQ(ComputeCompactAsioRingCapForCtl(352800U, 1024U, 1U), 65536U);
    NUDDC_EXPECT_EQ(ComputeCompactAsioRingCapForCtl(384000U, 1024U, 1U), 65536U);
    NUDDC_EXPECT_EQ(ComputeCompactAsioRingCapForCtl(384000U, 4096U, 1U), 65536U);
    NUDDC_EXPECT_EQ(ComputeCompactAsioRingCapForCtl(48000U,  1024U, 1U), 32768U);

    /* 3. ClassifyTuningClampsDiag matrix (incl. 8ms Q4->3 [INFO] vs 4ms Q4->3 [WARN]) */
    {
        NUDDC_TUNING_PARAMS t{};
        BuildPresetTuning(TuningPreset::UltraQuiet, 48000U, t);
        t.EffectiveUrbMs      = 16U;
        t.EffectiveQueueCount = 3U;
        t.EffectiveIirShiftK  = 6U;
        t.EffectiveFbUrbMs    = 16U;
        t.ClampedFlags        = 0U;

        const TuningClampsDiagResult noneRes =
            ClassifyTuningClampsDiag(NUDDC_OWNER_ASIO, NUDDC_STATE_RUNNING, 48000U, t);
        NUDDC_EXPECT_EQ(noneRes.status, TuningClampsDiagStatus::None);
        NUDDC_EXPECT_TRUE(noneRes.isOk);
        NUDDC_EXPECT_FALSE(noneRes.isInfo);
        NUDDC_EXPECT_FALSE(noneRes.isWarn);

        /* 384 kHz UltraQuiet 16->8, K 6->5 => ExpectedHighRateClamp ([INFO]) */
        NUDDC_TUNING_PARAMS hrUq = t;
        hrUq.EffectiveUrbMs     = 8U;
        hrUq.EffectiveIirShiftK = 5U;
        hrUq.ClampedFlags       = NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_IIR_SHIFT_K;
        const TuningClampsDiagResult hrUqRes =
            ClassifyTuningClampsDiag(NUDDC_OWNER_ASIO, NUDDC_STATE_RUNNING, 384000U, hrUq);
        NUDDC_EXPECT_EQ(hrUqRes.status, TuningClampsDiagStatus::ExpectedHighRateClamp);
        NUDDC_EXPECT_TRUE(hrUqRes.isInfo);
        NUDDC_EXPECT_FALSE(hrUqRes.isWarn);

        /* 384 kHz 8 ms with Q4..6 -> 3 => ExpectedHighRateClamp ([INFO]) */
        for (uint32_t reqQ : { 4U, 5U, 6U }) {
            NUDDC_TUNING_PARAMS q8 = t;
            q8.UrbMs               = 8U;
            q8.UrbQueueCount       = reqQ;
            q8.EffectiveUrbMs      = 8U;
            q8.EffectiveQueueCount = 3U;
            q8.FeedbackIirShiftK   = 5U;
            q8.EffectiveIirShiftK  = 5U;
            q8.ClampedFlags        = NUDDC_CLAMP_QUEUE_COUNT;
            const TuningClampsDiagResult q8Res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_ASIO, NUDDC_STATE_RUNNING, 384000U, q8);
            NUDDC_EXPECT_EQ(q8Res.status, TuningClampsDiagStatus::ExpectedHighRateClamp);
            NUDDC_EXPECT_TRUE(q8Res.isInfo);
            NUDDC_EXPECT_FALSE(q8Res.isWarn);
        }

        /* 384 kHz 4 ms with Q4 -> 3 => UnexpectedWarn ([WARN]!) */
        {
            NUDDC_TUNING_PARAMS badQ4 = t;
            badQ4.UrbMs               = 4U;
            badQ4.UrbQueueCount       = 4U;
            badQ4.EffectiveUrbMs      = 4U;
            badQ4.EffectiveQueueCount = 3U;
            badQ4.FeedbackIirShiftK   = 5U;
            badQ4.EffectiveIirShiftK  = 5U;
            badQ4.ClampedFlags        = NUDDC_CLAMP_QUEUE_COUNT;
            const TuningClampsDiagResult badQ4Res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_ASIO, NUDDC_STATE_RUNNING, 384000U, badQ4);
            NUDDC_EXPECT_EQ(badQ4Res.status, TuningClampsDiagStatus::UnexpectedWarn);
            NUDDC_EXPECT_TRUE(badQ4Res.isWarn);
            NUDDC_EXPECT_FALSE(badQ4Res.isInfo);
        }

        /* 384 kHz 4 ms with Q5..6 -> 4 => ExpectedHighRateClamp ([INFO]) */
        {
            NUDDC_TUNING_PARAMS okQ5 = t;
            okQ5.UrbMs               = 4U;
            okQ5.UrbQueueCount       = 6U;
            okQ5.EffectiveUrbMs      = 4U;
            okQ5.EffectiveQueueCount = 4U;
            okQ5.FeedbackIirShiftK   = 5U;
            okQ5.EffectiveIirShiftK  = 5U;
            okQ5.ClampedFlags        = NUDDC_CLAMP_QUEUE_COUNT;
            const TuningClampsDiagResult okQ5Res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_ASIO, NUDDC_STATE_RUNNING, 384000U, okQ5);
            NUDDC_EXPECT_EQ(okQ5Res.status, TuningClampsDiagStatus::ExpectedHighRateClamp);
            NUDDC_EXPECT_TRUE(okQ5Res.isInfo);
            NUDDC_EXPECT_FALSE(okQ5Res.isWarn);
        }

        /* 768 kHz 16->1, Q5->4, Fb 16->4, K 6->4 => ExpectedHighRateClamp ([INFO]) */
        {
            NUDDC_TUNING_PARAMS r768 = t;
            r768.UrbMs               = 16U;
            r768.UrbQueueCount       = 5U;
            r768.FbUrbMs             = 16U;
            r768.FeedbackIirShiftK   = 6U;
            r768.EffectiveUrbMs      = 1U;
            r768.EffectiveQueueCount = 4U;
            r768.EffectiveFbUrbMs    = 4U;
            r768.EffectiveIirShiftK  = 4U;
            r768.ClampedFlags        = NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_QUEUE_COUNT |
                                       NUDDC_CLAMP_FB_URB_MS | NUDDC_CLAMP_IIR_SHIFT_K;
            const TuningClampsDiagResult r768Res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_ASIO, NUDDC_STATE_RUNNING, 768000U, r768);
            NUDDC_EXPECT_EQ(r768Res.status, TuningClampsDiagStatus::ExpectedHighRateClamp);
            NUDDC_EXPECT_TRUE(r768Res.isInfo);
            NUDDC_EXPECT_FALSE(r768Res.isWarn);
        }

        /* < 352.8 kHz UrbMs clamp (e.g. 48 kHz 16->8) MUST stay UnexpectedWarn ([WARN]) */
        {
            NUDDC_TUNING_PARAMS lowWarn = t;
            lowWarn.EffectiveUrbMs = 8U;
            lowWarn.ClampedFlags   = NUDDC_CLAMP_URB_MS;
            const TuningClampsDiagResult lowWarnRes =
                ClassifyTuningClampsDiag(NUDDC_OWNER_ASIO, NUDDC_STATE_RUNNING, 48000U, lowWarn);
            NUDDC_EXPECT_EQ(lowWarnRes.status, TuningClampsDiagStatus::UnexpectedWarn);
            NUDDC_EXPECT_TRUE(lowWarnRes.isWarn);
        }

        /* WASAPI WaveRT period clamp stays ExpectedWaveRtClamp ([OK]) */
        {
            NUDDC_TUNING_PARAMS wrt = t;
            wrt.EffectiveUrbMs      = 2U;
            wrt.RateChangePrerollMs = 0U;
            wrt.ClampedFlags        = NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_PREROLL_MS;
            const TuningClampsDiagResult wrtRes =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, 48000U, wrt);
            NUDDC_EXPECT_EQ(wrtRes.status, TuningClampsDiagStatus::ExpectedWaveRtClamp);
            NUDDC_EXPECT_TRUE(wrtRes.isOk);
            NUDDC_EXPECT_FALSE(wrtRes.isWarn);
        }

        /* 384 kHz WASAPI Shared/Excl with UltraQuiet (WAVERT_BUFFER|URB_MS|IIR_SHIFT_K|PREROLL_MS) => [OK] */
        {
            NUDDC_TUNING_PARAMS wrt384 = t;
            wrt384.EffectiveUrbMs      = 2U;
            wrt384.EffectiveIirShiftK  = 5U;
            wrt384.RateChangePrerollMs = 0U;
            wrt384.ClampedFlags        = NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_URB_MS |
                                         NUDDC_CLAMP_IIR_SHIFT_K | NUDDC_CLAMP_PREROLL_MS;
            const TuningClampsDiagResult wrt384Res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, 384000U, wrt384);
            NUDDC_EXPECT_EQ(wrt384Res.status, TuningClampsDiagStatus::ExpectedWaveRtClamp);
            NUDDC_EXPECT_TRUE(wrt384Res.isOk);
            NUDDC_EXPECT_FALSE(wrt384Res.isWarn);

            /* 352.8 kHz WASAPI Excl 16ms + Blk16 fallback => [OK] */
            NUDDC_TUNING_PARAMS wrt352 = wrt384;
            wrt352.PacingMode   = NUDDC_PACING_INFRA_BLK16;
            wrt352.ClampedFlags |= NUDDC_CLAMP_PACING_MODE;
            const TuningClampsDiagResult wrt352Res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, 352800U, wrt352);
            NUDDC_EXPECT_EQ(wrt352Res.status, TuningClampsDiagStatus::ExpectedWaveRtClamp);
            NUDDC_EXPECT_TRUE(wrt352Res.isOk);
            NUDDC_EXPECT_FALSE(wrt352Res.isWarn);

            /* 384 kHz WASAPI with bogus IirK clamp (K 5->2) MUST stay [WARN] */
            NUDDC_TUNING_PARAMS wrtBadK = wrt384;
            wrtBadK.FeedbackIirShiftK  = 5U;
            wrtBadK.EffectiveIirShiftK = 2U;
            const TuningClampsDiagResult wrtBadKRes =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, 384000U, wrtBadK);
            NUDDC_EXPECT_EQ(wrtBadKRes.status, TuningClampsDiagStatus::UnexpectedWarn);
            NUDDC_EXPECT_TRUE(wrtBadKRes.isWarn);

            /* <= 192 kHz WASAPI with unexpected IirK clamp MUST stay [WARN] */
            const TuningClampsDiagResult wrtLowBadK =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, 48000U, wrt384);
            NUDDC_EXPECT_EQ(wrtLowBadK.status, TuningClampsDiagStatus::UnexpectedWarn);
            NUDDC_EXPECT_TRUE(wrtLowBadK.isWarn);
        }

        /* 384 kHz WASAPI Exclusive 65ms (period unclamped, only rate URB 16->8 + K 6->5) => [INFO] */
        {
            NUDDC_TUNING_PARAMS wrtExcl65 = t;
            wrtExcl65.EffectiveUrbMs     = 8U;
            wrtExcl65.EffectiveIirShiftK = 5U;
            wrtExcl65.ClampedFlags       = NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_IIR_SHIFT_K;
            const TuningClampsDiagResult wrtExcl65Res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, 384000U, wrtExcl65);
            NUDDC_EXPECT_EQ(wrtExcl65Res.status, TuningClampsDiagStatus::ExpectedHighRateClamp);
            NUDDC_EXPECT_TRUE(wrtExcl65Res.isInfo);
            NUDDC_EXPECT_FALSE(wrtExcl65Res.isWarn);
        }
    }
}

NUDDC_TEST(V28_StackBufFormattingEquivalenceAndBoundsSafety) {
    /* 1. Signed/unsigned integer equivalence against std::snprintf */
    {
        char ref[64]{};
        StackBuf<64> sb;

        const uint64_t uVals[] = { 0ULL, 1ULL, 9ULL, 10ULL, 42ULL, 0xFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL };
        for (uint64_t v : uVals) {
            std::snprintf(ref, sizeof(ref), "%llu", static_cast<unsigned long long>(v));
            sb.Reset();
            sb.PutU64(v);
            NUDDC_EXPECT_FALSE(sb.Truncated());
            NUDDC_EXPECT_EQ(sb.ToString(), std::string(ref));
            NUDDC_EXPECT_EQ(sb.Size(), std::strlen(ref));
            NUDDC_EXPECT_EQ(sb.Data()[sb.Size()], '\0');
        }

        const int64_t iVals[] = {
            0LL, 1LL, -1LL, -9LL, -10LL,
            static_cast<int64_t>((std::numeric_limits<int32_t>::min)()),
            static_cast<int64_t>((std::numeric_limits<int32_t>::max)()),
            (std::numeric_limits<int64_t>::min)(),
            (std::numeric_limits<int64_t>::max)()
        };
        for (int64_t v : iVals) {
            std::snprintf(ref, sizeof(ref), "%lld", static_cast<long long>(v));
            sb.Reset();
            sb.PutI64(v);
            NUDDC_EXPECT_FALSE(sb.Truncated());
            NUDDC_EXPECT_EQ(sb.ToString(), std::string(ref));
            NUDDC_EXPECT_EQ(sb.Data()[sb.Size()], '\0');
        }
    }

    /* 2. Hex formatting: lower/upper, width padding, wider-than-width values */
    {
        StackBuf<64> sb;
        sb.PutHex(0ULL, false, 0U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("0"));

        sb.Reset();
        sb.PutHex(0ULL, true, 4U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("0000"));

        sb.Reset();
        sb.PutHex(0x20B1ULL, true, 4U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("20B1"));

        sb.Reset();
        sb.PutHex(0x00010000ULL, false, 8U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("00010000"));

        sb.Reset();
        sb.PutHex(0xC0010000ULL, true, 8U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("C0010000"));

        sb.Reset();
        sb.PutHex(0x1A2BULL, false, 2U); /* Value wider than minWidth must not truncate */
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("1a2b"));

        sb.Reset();
        sb.PutHex(0xFFFFFFFFFFFFFFFFULL, true, 0U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("FFFFFFFFFFFFFFFF"));

        sb.Reset();
        sb.PutHex(0x1ULL, true, 20U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("00000000000000000001"));
    }

    /* 3. Fixed-point & floating-point formatting edge cases */
    {
        StackBuf<64> sb;
        sb.PutFixed(0.0, 1U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("0.0"));

        sb.Reset();
        sb.PutFixed(-0.0, 1U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("0.0"));

        sb.Reset();
        sb.PutFixed(-0.04, 1U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("0.0"));

        sb.Reset();
        sb.PutFixed(-0.05, 2U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("-0.05"));

        sb.Reset();
        sb.PutFixed(-0.06, 1U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("-0.1"));

        sb.Reset();
        sb.PutFixed(-12.34, 1U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("-12.3"));

        sb.Reset();
        sb.PutFixed(24.00012, 5U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("24.00012"));

        sb.Reset();
        sb.PutFixed(100.0, 2U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("100.00"));

        sb.Reset();
        sb.PutFixed(99.996, 2U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("100.00"));

        sb.Reset();
        sb.PutFixed(0.25, 1U); /* Round half to even */
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("0.2"));

        sb.Reset();
        sb.PutFixed(0.75, 1U); /* Round half to even */
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("0.8"));

        sb.Reset();
        sb.PutFixed(42.6, 0U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("43"));

        sb.Reset();
        sb.PutFixed(std::numeric_limits<double>::quiet_NaN(), 2U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("nan"));

        sb.Reset();
        sb.PutFixed(1.0e300, 2U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("inf"));

        sb.Reset();
        sb.PutFixed(-1.0e300, 2U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("-inf"));

        sb.Reset();
        sb.PutFixedX100(0U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("0.00"));

        sb.Reset();
        sb.PutFixedX100(5U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("0.05"));

        sb.Reset();
        sb.PutFixedX100(1425U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("14.25"));

        sb.Reset();
        sb.PutFixedX100(0xFFFFFFFFU);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("42949672.95"));
    }

    /* 4. Small-buffer truncation safety, NUL-termination, sentinel guards & null/zero cap */
    {
        StackBuf<1> b1;
        NUDDC_EXPECT_TRUE(b1.Empty());
        NUDDC_EXPECT_FALSE(b1.Truncated());
        NUDDC_EXPECT_EQ(b1.Data()[0], '\0');
        b1.PutChar('A').PutStr("hello").PutU64(12345ULL).PutHex(0xABCDULL, true, 8U);
        NUDDC_EXPECT_TRUE(b1.Empty());
        NUDDC_EXPECT_TRUE(b1.Truncated());
        NUDDC_EXPECT_EQ(b1.Data()[0], '\0');

        StackBuf<4> b4; /* 3 usable chars + NUL */
        b4.PutStr("abc");
        NUDDC_EXPECT_FALSE(b4.Truncated());
        NUDDC_EXPECT_EQ(b4.ToString(), std::string("abc"));
        NUDDC_EXPECT_EQ(b4.Data()[3], '\0');
        b4.PutChar('d');
        NUDDC_EXPECT_TRUE(b4.Truncated());
        NUDDC_EXPECT_EQ(b4.ToString(), std::string("abc"));
        NUDDC_EXPECT_EQ(b4.Data()[3], '\0');

        b4.Reset();
        NUDDC_EXPECT_FALSE(b4.Truncated());
        b4.PutHex(0xABULL, true, 4U); /* "00AB" truncated to "00A" */
        NUDDC_EXPECT_TRUE(b4.Truncated());
        NUDDC_EXPECT_EQ(b4.ToString(), std::string("00A"));
        NUDDC_EXPECT_EQ(b4.Data()[3], '\0');

        b4.Reset();
        b4.PutHex(0xABULL, true, 1000000U); /* Huge minWidth bounded O(cap) */
        NUDDC_EXPECT_TRUE(b4.Truncated());
        NUDDC_EXPECT_EQ(b4.ToString(), std::string("000"));
        NUDDC_EXPECT_EQ(b4.Data()[3], '\0');

        b4.Reset();
        b4.PutI64((std::numeric_limits<int64_t>::min)());
        NUDDC_EXPECT_TRUE(b4.Truncated());
        NUDDC_EXPECT_EQ(b4.ToString(), std::string("-92"));
        NUDDC_EXPECT_EQ(b4.Data()[3], '\0');

        /* Sentinel guard around raw StrBuf(buf, cap) */
        char guarded[8];
        std::memset(guarded, 0x5A, sizeof(guarded));
        StrBuf raw(guarded + 1, 5U); /* indices 1..5, sentinels at 0 and 6..7 */
        raw.PutStr("0123456789");
        NUDDC_EXPECT_TRUE(raw.Truncated());
        NUDDC_EXPECT_EQ(raw.Size(), static_cast<size_t>(4U));
        NUDDC_EXPECT_EQ(raw.ToString(), std::string("0123"));
        NUDDC_EXPECT_EQ(guarded[0], static_cast<char>(0x5A));
        NUDDC_EXPECT_EQ(guarded[5], '\0');
        NUDDC_EXPECT_EQ(guarded[6], static_cast<char>(0x5A));
        NUDDC_EXPECT_EQ(guarded[7], static_cast<char>(0x5A));

        /* Null/zero capacity StrBuf and null input strings */
        StrBuf nullBuf(nullptr, 0U);
        nullBuf.PutStr("abc").PutU32(42U);
        NUDDC_EXPECT_TRUE(nullBuf.Truncated());
        NUDDC_EXPECT_EQ(std::string(nullBuf.CStr()), std::string(""));
        StackBuf<16> sNull;
        sNull.PutStr(nullptr).PutStrLen(nullptr, 4U).PutStr("").PutStrLen("abcdef", 3U);
        NUDDC_EXPECT_FALSE(sNull.Truncated());
        NUDDC_EXPECT_EQ(sNull.ToString(), std::string("abc"));
    }

    /* 5. Format*To direct chaining into non-empty StrBuf matches std::string wrappers exactly */
    {
        StackBuf<256> sb;
        sb.PutStr("P=");
        FormatClampedFlagsTo(sb, NUDDC_CLAMP_URB_MS | 0x80000000U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("P=") + ClampedFlagsToString(NUDDC_CLAMP_URB_MS | 0x80000000U));
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("P=UrbMs|0x80000000"));

        sb.Reset();
        sb.PutStr("D=");
        FormatContiguousDmaFlagsTo(sb, NUDDC_DMA_FLAG_OUT_BELOW_4GB | 0x10000U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("D=") + ContiguousDmaFlagsToString(NUDDC_DMA_FLAG_OUT_BELOW_4GB | 0x10000U));
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("D=Out<4GB|0x10000"));

        sb.Reset();
        sb.PutStr("R=");
        FormatSupportedRatesTo(sb, NUDDC_RATE_BIT_44100 | NUDDC_RATE_BIT_384000);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("R=44.1k, 384k"));

        sb.Reset();
        sb.PutStr("R0=");
        FormatSupportedRatesTo(sb, 0U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("R0=(none)"));

        sb.Reset();
        sb.PutStr("PPM=");
        FormatPpmTagTo(sb, 24.00012, 192000U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("PPM=(5.0 ppm)"));

        sb.Reset();
        sb.PutStr("BUF=");
        FormatBufferSettingTo(sb, true, 132U);
        NUDDC_EXPECT_EQ(sb.ToString(), std::string("BUF=") + FormatBufferSetting(true, 132U));
        NUDDC_EXPECT_TRUE(sb.ToString().find("[WARN:") != std::string::npos);
    }

    /* 6. Usage dynamic block fits cleanly in StackBuf<kUsageDynamicBlockBufCap> without truncation */
    {
        StackBuf<kUsageDynamicBlockBufCap> usageMid;
        FormatUsageDynamicBlockTo(usageMid);
        NUDDC_EXPECT_FALSE(usageMid.Truncated());
        NUDDC_EXPECT_TRUE(usageMid.Size() > 255U);
        NUDDC_EXPECT_TRUE(usageMid.Size() < kUsageDynamicBlockBufCap);
        const std::string usageText = usageMid.ToString();
        NUDDC_EXPECT_TRUE(usageText.find("--pacing ds|simple|blk16") != std::string::npos);
        NUDDC_EXPECT_TRUE(usageText.find("--k 0..7") != std::string::npos);
        NUDDC_EXPECT_TRUE(usageText.find("Feedback IIR shift k (2^-k)\n") != std::string::npos);

        /* Confirm the prior 256-byte capacity would indeed truncate this exact block */
        StackBuf<256> oldSmall;
        FormatUsageDynamicBlockTo(oldSmall);
        NUDDC_EXPECT_TRUE(oldSmall.Truncated());
    }
}

NUDDC_TEST(V28_HighRate352_384InvalidUrbFallback8ms) {
    /* Verify invalid/unset UrbMs & EffectiveUrbMs fallback at 352.8/384 kHz uses 8 ms (not 4 ms).
     * At buf=4096, ringCap=32768 (maxSafeFill=16384), Q=3, reqBatch=2x:
     *   - 8 ms fallback: inFlight >= 8484 -> 8484 + 8192 > 16384 -> snaps 2x -> eff 1x
     *   - 4 ms explicit: inFlight <= 4624 -> 4624 + 8192 <= 16384 -> stays 2x
     */
    for (uint32_t rate : { 352800U, 384000U }) {
        NUDDC_TUNING_PARAMS tInvalid{};
        BuildPresetTuning(TuningPreset::UltraQuiet, rate, tInvalid);
        tInvalid.UrbMs               = 0U;
        tInvalid.EffectiveUrbMs      = 0U;
        tInvalid.UrbQueueCount       = 3U;
        tInvalid.EffectiveQueueCount = 3U;
        tInvalid.ExtFlags            = NUDDC_EXT_SET_BATCH_CODE(tInvalid.ExtFlags, NUDDC_ASIO_BATCH_2X);

        const std::string fallbackStr = FormatAsioBatchSummaryLive(tInvalid, rate, 4096U, 32768U);
        NUDDC_EXPECT_TRUE(fallbackStr.find("2x -> eff 1x") == 0U);

        /* Contrast with explicit 4 ms URB -> stays 2x */
        NUDDC_TUNING_PARAMS t4ms = tInvalid;
        t4ms.EffectiveUrbMs = 4U;
        const std::string fourMsStr = FormatAsioBatchSummaryLive(t4ms, rate, 4096U, 32768U);
        NUDDC_EXPECT_TRUE(fourMsStr.find("2x (playback-only") == 0U);

        /* Out-of-range UrbMs (32) also uses 8 ms fallback */
        NUDDC_TUNING_PARAMS tOor = tInvalid;
        tOor.UrbMs          = 32U;
        tOor.EffectiveUrbMs = 32U;
        const std::string oorStr = FormatAsioBatchSummaryLive(tOor, rate, 4096U, 32768U);
        NUDDC_EXPECT_EQ(oorStr, fallbackStr);
    }

    /* >= 705.6 kHz invalid URB falls back to 1 ms (stays 2x at buf=4096, ringCap=32768, Q=3) */
    for (uint32_t rate : { 705600U, 768000U }) {
        NUDDC_TUNING_PARAMS tUltra{};
        BuildPresetTuning(TuningPreset::UltraQuiet, rate, tUltra);
        tUltra.UrbMs               = 0U;
        tUltra.EffectiveUrbMs      = 0U;
        tUltra.UrbQueueCount       = 3U;
        tUltra.EffectiveQueueCount = 3U;
        tUltra.ExtFlags            = NUDDC_EXT_SET_BATCH_CODE(tUltra.ExtFlags, NUDDC_ASIO_BATCH_2X);
        const std::string ultraStr = FormatAsioBatchSummaryLive(tUltra, rate, 4096U, 32768U);
        NUDDC_EXPECT_TRUE(ultraStr.find("2x (playback-only") == 0U);
    }

    /* <= 192 kHz invalid URB falls back to 16 ms (snaps 2x -> eff 1x at 192k, buf=4096, ringCap=32768, Q=3) */
    {
        NUDDC_TUNING_PARAMS t192{};
        BuildPresetTuning(TuningPreset::UltraQuiet, 192000U, t192);
        t192.UrbMs               = 0U;
        t192.EffectiveUrbMs      = 0U;
        t192.UrbQueueCount       = 3U;
        t192.EffectiveQueueCount = 3U;
        t192.ExtFlags            = NUDDC_EXT_SET_BATCH_CODE(t192.ExtFlags, NUDDC_ASIO_BATCH_2X);
        const std::string s192 = FormatAsioBatchSummaryLive(t192, 192000U, 4096U, 32768U);
        NUDDC_EXPECT_TRUE(s192.find("2x -> eff 1x") == 0U);
    }
}

NUDDC_TEST(C1_HighRateWasapiPrerollClampNoFalseWarn) {
    /* 1. 352.8 / 384 kHz WASAPI 8 ms x Q3 with URB_MS | IIR_SHIFT_K | PREROLL_MS (no WAVERT_BUFFER) -> ExpectedWaveRtClamp (0 false warn) */
    for (uint32_t sr : { 352800U, 384000U }) {
        NUDDC_TUNING_PARAMS t{};
        BuildPresetTuning(TuningPreset::UltraQuiet, sr, t);
        t.UrbMs = 16U;
        t.EffectiveUrbMs = 8U;
        t.UrbQueueCount = 3U;
        t.EffectiveQueueCount = 3U;
        t.FeedbackIirShiftK = 6U;
        t.EffectiveIirShiftK = 5U;
        t.RateChangePrerollMs = 0U;
        t.ClampedFlags = NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_IIR_SHIFT_K | NUDDC_CLAMP_PREROLL_MS;
        {
            const TuningClampsDiagResult res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, sr, t);
            NUDDC_EXPECT_EQ(res.status, TuningClampsDiagStatus::ExpectedWaveRtClamp);
            NUDDC_EXPECT_TRUE(res.isOk);
            NUDDC_EXPECT_FALSE(res.isInfo);
            NUDDC_EXPECT_FALSE(res.isWarn);
        }

        /* Also valid with Queue Q4->Q3 + PrerollMs == NUDDC_MAX_WASAPI_EXCL_PREROLL_MS (200 ms) */
        t.UrbQueueCount = 4U;
        t.EffectiveQueueCount = 3U;
        t.RateChangePrerollMs = NUDDC_MAX_WASAPI_EXCL_PREROLL_MS;
        t.ClampedFlags = NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_QUEUE_COUNT | NUDDC_CLAMP_IIR_SHIFT_K | NUDDC_CLAMP_PREROLL_MS;
        {
            const TuningClampsDiagResult res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, sr, t);
            NUDDC_EXPECT_EQ(res.status, TuningClampsDiagStatus::ExpectedWaveRtClamp);
            NUDDC_EXPECT_TRUE(res.isOk);
            NUDDC_EXPECT_FALSE(res.isWarn);
        }

        /* Exceeding WASAPI exclusive preroll ceiling (201 ms > 200 ms) MUST WARN */
        t.RateChangePrerollMs = NUDDC_MAX_WASAPI_EXCL_PREROLL_MS + 1U;
        {
            const TuningClampsDiagResult res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, sr, t);
            NUDDC_EXPECT_EQ(res.status, TuningClampsDiagStatus::UnexpectedWarn);
            NUDDC_EXPECT_TRUE(res.isWarn);
        }

        /* Bogus high-rate EffectiveUrbMs (16->1 without WAVERT_BUFFER) MUST still WARN */
        t.RateChangePrerollMs = 0U;
        t.EffectiveUrbMs = 1U;
        t.ClampedFlags = NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_PREROLL_MS;
        {
            const TuningClampsDiagResult res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, sr, t);
            NUDDC_EXPECT_EQ(res.status, TuningClampsDiagStatus::UnexpectedWarn);
            NUDDC_EXPECT_TRUE(res.isWarn);
        }

        /* Bogus 4 ms Queue Q4->Q3 without WAVERT_BUFFER MUST still WARN */
        t.EffectiveUrbMs = 4U;
        t.UrbQueueCount = 4U;
        t.EffectiveQueueCount = 3U;
        t.ClampedFlags = NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_QUEUE_COUNT | NUDDC_CLAMP_PREROLL_MS;
        {
            const TuningClampsDiagResult res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, sr, t);
            NUDDC_EXPECT_EQ(res.status, TuningClampsDiagStatus::UnexpectedWarn);
            NUDDC_EXPECT_TRUE(res.isWarn);
        }

        /* High-rate WASAPI without PREROLL_MS remains ExpectedHighRateClamp ([INFO]) */
        t.EffectiveUrbMs = 8U;
        t.UrbQueueCount = 3U;
        t.EffectiveQueueCount = 3U;
        t.RateChangePrerollMs = 40U;
        t.ClampedFlags = NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_IIR_SHIFT_K;
        {
            const TuningClampsDiagResult res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, sr, t);
            NUDDC_EXPECT_EQ(res.status, TuningClampsDiagStatus::ExpectedHighRateClamp);
            NUDDC_EXPECT_TRUE(res.isInfo);
            NUDDC_EXPECT_FALSE(res.isWarn);
        }

        /* 2. 352.8 / 384 kHz ASIO with unexpected PREROLL_MS MUST still WARN */
        t.ClampedFlags = NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_IIR_SHIFT_K | NUDDC_CLAMP_PREROLL_MS;
        {
            const TuningClampsDiagResult res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_ASIO, NUDDC_STATE_RUNNING, sr, t);
            NUDDC_EXPECT_EQ(res.status, TuningClampsDiagStatus::UnexpectedWarn);
            NUDDC_EXPECT_TRUE(res.isWarn);
        }
    }

    /* 3. 44.1 kHz WASAPI with URB_MS / QUEUE_COUNT WITHOUT WAVERT_BUFFER MUST still WARN */
    {
        NUDDC_TUNING_PARAMS t44{};
        BuildPresetTuning(TuningPreset::UltraQuiet, 44100U, t44);
        t44.EffectiveUrbMs = 8U;
        t44.EffectiveQueueCount = 3U;
        t44.RateChangePrerollMs = 0U;
        t44.ClampedFlags = NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_PREROLL_MS;
        {
            const TuningClampsDiagResult res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, 44100U, t44);
            NUDDC_EXPECT_EQ(res.status, TuningClampsDiagStatus::UnexpectedWarn);
            NUDDC_EXPECT_TRUE(res.isWarn);
        }

        t44.ClampedFlags = NUDDC_CLAMP_URB_MS;
        {
            const TuningClampsDiagResult res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, 44100U, t44);
            NUDDC_EXPECT_EQ(res.status, TuningClampsDiagStatus::UnexpectedWarn);
            NUDDC_EXPECT_TRUE(res.isWarn);
        }

        t44.EffectiveUrbMs = 16U;
        t44.UrbQueueCount = 4U;
        t44.EffectiveQueueCount = 3U;
        t44.ClampedFlags = NUDDC_CLAMP_QUEUE_COUNT | NUDDC_CLAMP_PREROLL_MS;
        {
            const TuningClampsDiagResult res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, 44100U, t44);
            NUDDC_EXPECT_EQ(res.status, TuningClampsDiagStatus::UnexpectedWarn);
            NUDDC_EXPECT_TRUE(res.isWarn);
        }

        /* Preroll-only clamp at 44.1 kHz WASAPI remains ExpectedWaveRtClamp ([OK]) */
        t44.UrbQueueCount = 3U;
        t44.EffectiveQueueCount = 3U;
        t44.ClampedFlags = NUDDC_CLAMP_PREROLL_MS;
        {
            const TuningClampsDiagResult res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, 44100U, t44);
            NUDDC_EXPECT_EQ(res.status, TuningClampsDiagStatus::ExpectedWaveRtClamp);
            NUDDC_EXPECT_TRUE(res.isOk);
            NUDDC_EXPECT_FALSE(res.isWarn);
        }

        /* PREROLL_MS-only over-ceiling (201 ms) at 44.1 kHz MUST WARN (200 ms boundary passes) */
        t44.RateChangePrerollMs = NUDDC_MAX_WASAPI_EXCL_PREROLL_MS;
        {
            const TuningClampsDiagResult res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, 44100U, t44);
            NUDDC_EXPECT_EQ(res.status, TuningClampsDiagStatus::ExpectedWaveRtClamp);
            NUDDC_EXPECT_TRUE(res.isOk);
        }
        t44.RateChangePrerollMs = NUDDC_MAX_WASAPI_EXCL_PREROLL_MS + 1U;
        {
            const TuningClampsDiagResult res =
                ClassifyTuningClampsDiag(NUDDC_OWNER_WASAPI, NUDDC_STATE_RUNNING, 44100U, t44);
            NUDDC_EXPECT_EQ(res.status, TuningClampsDiagStatus::UnexpectedWarn);
            NUDDC_EXPECT_TRUE(res.isWarn);
        }
    }
}

NUDDC_TEST(C_R4_3_ExtFlagsStatusPriorityAndBoolToggleTable) {
    /* 1. Status-first formatting prevents FbSparse=OFF / ChainedMdl=OFF contradiction when STAT is set without REQ */
    {
        NUDDC_EXPECT_EQ(ExtFlagsToString(static_cast<uint16_t>(NUDDC_EXT_STAT_FB_SPARSE_ACTIVE)),
                        std::string("FbSparse=ACTIVE, ChainedMdl=OFF, PpmCache=OFF"));
        NUDDC_EXPECT_EQ(ExtFlagsToString(static_cast<uint16_t>(NUDDC_EXT_STAT_FB_SPARSE_FALLBACK)),
                        std::string("FbSparse=FALLBACK, ChainedMdl=OFF, PpmCache=OFF"));
        NUDDC_EXPECT_EQ(ExtFlagsToString(static_cast<uint16_t>(NUDDC_EXT_REQ_FB_SPARSE_1PKT | NUDDC_EXT_STAT_FB_SPARSE_ACTIVE)),
                        std::string("FbSparse=ON, ChainedMdl=OFF, PpmCache=OFF"));
        NUDDC_EXPECT_EQ(ExtFlagsToString(static_cast<uint16_t>(NUDDC_EXT_REQ_FB_SPARSE_1PKT)),
                        std::string("FbSparse=ON(req), ChainedMdl=OFF, PpmCache=OFF"));
        NUDDC_EXPECT_EQ(ExtFlagsToString(static_cast<uint16_t>(NUDDC_EXT_REQ_FB_SPARSE_1PKT | NUDDC_EXT_STAT_FB_SPARSE_FALLBACK)),
                        std::string("FbSparse=FALLBACK, ChainedMdl=OFF, PpmCache=OFF"));
        NUDDC_EXPECT_EQ(ExtFlagsToString(0x0000U), std::string("FbSparse=OFF, ChainedMdl=OFF, PpmCache=OFF"));

        /* Symmetric ChainedMdl status-first formatting */
        NUDDC_EXPECT_EQ(ExtFlagsToString(static_cast<uint16_t>(NUDDC_EXT_STAT_CHAINED_MDL_ACTIVE)),
                        std::string("FbSparse=OFF, ChainedMdl=ACTIVE, PpmCache=OFF"));
        NUDDC_EXPECT_EQ(ExtFlagsToString(static_cast<uint16_t>(NUDDC_EXT_STAT_CHAINED_MDL_FALLBACK)),
                        std::string("FbSparse=OFF, ChainedMdl=FALLBACK, PpmCache=OFF"));
    }

    /* 2. C-R4-3: Table-driven boolean toggles in ParseTuneArgs preserve exact semantics, error messages & rollback */
    {
        NUDDC_TUNING_PARAMS p{};
        bool mod = false;
        bool asioOnly = false;
        std::string err;

        const char* argsOff[] = {
            "--zerocopy", "copy",
            "--fb-align", "asap",
            "--fb-sparse", "contiguous",
            "--chained-mdl", "off",
            "--ppm-cache", "0",
            "--telem", "silent"
        };
        p.ZeroCopyMode = 1U;
        p.FbPhaseAlign = 1U;
        p.ExtFlags = NUDDC_EXT_REQ_DEFAULT_MASK;
        p.TelemetryMode = NUDDC_TELEM_FULL;
        NUDDC_EXPECT_TRUE(ParseTuneArgs(12, argsOff, p, mod, asioOnly, err));
        NUDDC_EXPECT_TRUE(mod);
        NUDDC_EXPECT_FALSE(asioOnly);
        NUDDC_EXPECT_EQ(p.ZeroCopyMode, 0U);
        NUDDC_EXPECT_EQ(p.FbPhaseAlign, 0U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(p.ExtFlags), 0U);
        NUDDC_EXPECT_EQ(p.TelemetryMode, static_cast<uint32_t>(NUDDC_TELEM_SILENT));

        const char* argsOn[] = {
            "--zerocopy", "zerocopy",
            "--fb-align", "explicit",
            "--fb-sparse", "sparse",
            "--chained-mdl", "on",
            "--ppm-cache", "1",
            "--telem", "full"
        };
        NUDDC_EXPECT_TRUE(ParseTuneArgs(12, argsOn, p, mod, asioOnly, err));
        NUDDC_EXPECT_EQ(p.ZeroCopyMode, 1U);
        NUDDC_EXPECT_EQ(p.FbPhaseAlign, 1U);
        NUDDC_EXPECT_EQ(static_cast<uint32_t>(p.ExtFlags), static_cast<uint32_t>(NUDDC_EXT_REQ_DEFAULT_MASK));
        NUDDC_EXPECT_EQ(p.TelemetryMode, static_cast<uint32_t>(NUDDC_TELEM_FULL));

        /* Transactional rollback on invalid toggle argument */
        const char* badArgs[] = { "--zerocopy", "0", "--fb-sparse", "invalid" };
        NUDDC_EXPECT_FALSE(ParseTuneArgs(4, badArgs, p, mod, asioOnly, err));
        NUDDC_EXPECT_EQ(err, std::string("--fb-sparse must be 0 or 1."));
        NUDDC_EXPECT_EQ(p.ZeroCopyMode, 1U);
    }
}

NUDDC_TEST(Stage5_CU_T1_2_CustomExpectedDpcCoreCollisionDiag) {
    auto isPureAscii = [](const std::string& s) -> bool {
        for (unsigned char c : s) {
            if (c < 0x20U || c > 0x7EU) {
                return false;
            }
        }
        return true;
    };

    /* 0. Generic xHCI single-CPU IRQ affinity mask resolution (Intel/AMD/ASMedia/Renesas) */
    {
        uint32_t cpuIdx = 99U;
        NUDDC_EXPECT_FALSE(TryResolvePinnedSingleCpuFromMask(0ULL, cpuIdx));
        NUDDC_EXPECT_FALSE(TryResolvePinnedSingleCpuFromMask(0x3ULL, cpuIdx));
        NUDDC_EXPECT_FALSE(TryResolvePinnedSingleCpuFromMask(0xFFULL, cpuIdx));
        NUDDC_EXPECT_TRUE(TryResolvePinnedSingleCpuFromMask(1ULL << 0, cpuIdx));
        NUDDC_EXPECT_EQ(cpuIdx, 0U);
        NUDDC_EXPECT_TRUE(TryResolvePinnedSingleCpuFromMask(1ULL << 1, cpuIdx));
        NUDDC_EXPECT_EQ(cpuIdx, 1U);
        NUDDC_EXPECT_TRUE(TryResolvePinnedSingleCpuFromMask(1ULL << 3, cpuIdx));
        NUDDC_EXPECT_EQ(cpuIdx, 3U);
        NUDDC_EXPECT_TRUE(TryResolvePinnedSingleCpuFromMask(1ULL << 63, cpuIdx));
        NUDDC_EXPECT_EQ(cpuIdx, 63U);
    }

    /* 1. ClassifyLiveAsioCpuDiag with default (expectedDpcCore=1) and custom (expectedDpcCore=3) */
    {
        /* Custom DPC #3: live auto-follow onto #3 MUST WARN (not Info!) */
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 3U, 2U, 3U), AsioCpuDiagSeverity::Warn);
        /* Custom DPC #3: active == target == DPC #3 MUST STILL WARN (Trap 2A priority!) */
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 3U, 3U, 3U), AsioCpuDiagSeverity::Warn);
        /* OS CPU #0: active == target == 0 MUST STILL WARN even with custom DPC #3 */
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 0U, 0U, 3U), AsioCpuDiagSeverity::Warn);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 0U, 2U, 3U), AsioCpuDiagSeverity::Warn);
        /* Public Edition ABI sentinel (NUDDC_CPU_UNCHANGED = 0xFFFFFFFFU = Worker=pending) -> Ok;
         * corrupt CPU indices in [64, 0xFFFFFFFE] MUST STILL WARN */
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, NUDDC_CPU_UNCHANGED, NUDDC_CPU_UNCHANGED, 3U), AsioCpuDiagSeverity::Ok);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, NUDDC_CPU_UNCHANGED, 2U, 3U), AsioCpuDiagSeverity::Ok);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 64U, 2U, 3U), AsioCpuDiagSeverity::Warn);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 0xFFFFFFFEU, 2U, 3U), AsioCpuDiagSeverity::Warn);
        /* Separated custom layout (DPC #3 + live ASIO #2 == target #2) -> Ok */
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 2U, 2U, 3U), AsioCpuDiagSeverity::Ok);
        /* Swapped custom layout (DPC #3 + live ASIO #1): exact target -> Ok, auto-follow -> Info */
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 1U, 1U, 3U), AsioCpuDiagSeverity::Ok);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 1U, 2U, 3U), AsioCpuDiagSeverity::Info);
        /* 2-bit split (DPC #1 + live ASIO #3, target #2) -> Info */
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 3U, 2U, 1U), AsioCpuDiagSeverity::Info);
        /* Public edition default target=auto (NUDDC_CPU_UNCHANGED): separated -> Ok, collision -> Warn */
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 4U, NUDDC_CPU_UNCHANGED, 3U), AsioCpuDiagSeverity::Ok);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 3U, NUDDC_CPU_UNCHANGED, 3U), AsioCpuDiagSeverity::Warn);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 0U, NUDDC_CPU_UNCHANGED, 3U), AsioCpuDiagSeverity::Warn);
        /* Idle / non-owner -> Ok even if activeCpu == expectedDpcCore */
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(false, true, 3U, 2U, 3U), AsioCpuDiagSeverity::Ok);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, false, 3U, 2U, 3U), AsioCpuDiagSeverity::Ok);
    }

    /* 2. EvaluateCpuTopologyDiag with custom expectedDpcCore=3 across hybrid, CLI 0xFF0, uniform8, uniform2 */
    CpuTopologySnapshot hybridUnparked{};
    hybridUnparked.cpuSetQueryOk    = true;
    hybridUnparked.cacheQueryOk     = true;
    hybridUnparked.affinityOk       = true;
    hybridUnparked.isHybrid         = true;
    hybridUnparked.logicalCpuCount  = 12U;
    hybridUnparked.pCoreMask        = 0x00FULL; /* CPUs 0..3 all unparked P-Cores */
    hybridUnparked.eCoreMask        = 0xFF0ULL;
    hybridUnparked.parkedMask       = 0x000ULL;
    hybridUnparked.procAffinityMask = 0xFFFULL;
    hybridUnparked.sysAffinityMask  = 0xFFFULL;

    /* 2a. Live ASIO worker auto-following onto custom DPC #3 MUST WARN (TargetCollidesOsOrXhci) */
    {
        const CpuTopologyDiagResult r = EvaluateCpuTopologyDiag(hybridUnparked, 2U, true, 3U, false, 3U);
        NUDDC_EXPECT_EQ(r.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
        NUDDC_EXPECT_TRUE(r.isWarn);
        NUDDC_EXPECT_FALSE(r.isInfo);
        NUDDC_EXPECT_TRUE(isPureAscii(r.summary));
        NUDDC_EXPECT_TRUE(r.summary.find("CPU #3") != std::string::npos);
        NUDDC_EXPECT_TRUE(r.summary.find("DPC core #3") != std::string::npos);
    }

    /* 2b. Live ASIO worker colliding with custom DPC #3 MUST STILL WARN even under CLI ProcMask=0xFF0! */
    {
        CpuTopologySnapshot cliInherited = hybridUnparked;
        cliInherited.procAffinityMask    = 0xFF0ULL;

        const CpuTopologyDiagResult rCol = EvaluateCpuTopologyDiag(cliInherited, 2U, true, 3U, false, 3U);
        NUDDC_EXPECT_EQ(rCol.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
        NUDDC_EXPECT_TRUE(rCol.isWarn);
        NUDDC_EXPECT_TRUE(isPureAscii(rCol.summary));

        /* Live ASIO worker on OS CPU #0 under CLI ProcMask=0xFF0 MUST STILL WARN with clear wording */
        const CpuTopologyDiagResult rZero = EvaluateCpuTopologyDiag(cliInherited, 2U, true, 0U, false, 3U);
        NUDDC_EXPECT_EQ(rZero.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
        NUDDC_EXPECT_TRUE(rZero.isWarn);
        NUDDC_EXPECT_TRUE(isPureAscii(rZero.summary));
        NUDDC_EXPECT_TRUE(rZero.summary.find("CPU #0") != std::string::npos);
        NUDDC_EXPECT_TRUE(rZero.summary.find("collides with OS timer #0; xHCI DPC is #3") != std::string::npos);
        NUDDC_EXPECT_TRUE(rZero.summary.find("collides with OS/xHCI DPC #3") == std::string::npos);

        /* Clean separated target #2 + live #2 under CLI ProcMask=0xFF0 preserves [INFO] CliShellMaskExcluded */
        const CpuTopologyDiagResult rClean = EvaluateCpuTopologyDiag(cliInherited, 2U, true, 2U, false, 3U);
        NUDDC_EXPECT_EQ(rClean.status, CpuTopologyDiagStatus::CliShellMaskExcluded);
        NUDDC_EXPECT_FALSE(rClean.isWarn);
        NUDDC_EXPECT_TRUE(rClean.isInfo);
        NUDDC_EXPECT_TRUE(isPureAscii(rClean.summary));
    }

    /* 2c. Target ASIO CPU configured to custom DPC #3 -> TargetCollidesOsOrXhci WARN */
    {
        const CpuTopologyDiagResult r = EvaluateCpuTopologyDiag(hybridUnparked, 3U, false, 0U, false, 3U);
        NUDDC_EXPECT_EQ(r.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
        NUDDC_EXPECT_TRUE(r.isWarn);
        NUDDC_EXPECT_TRUE(isPureAscii(r.summary));
        NUDDC_EXPECT_TRUE(r.summary.find("#0/#3") != std::string::npos);
    }

    /* 2d. Separated custom DPC #3 + ASIO #2 -> Healthy */
    {
        const CpuTopologyDiagResult r = EvaluateCpuTopologyDiag(hybridUnparked, 2U, true, 2U, false, 3U);
        NUDDC_EXPECT_EQ(r.status, CpuTopologyDiagStatus::Healthy);
        NUDDC_EXPECT_FALSE(r.isWarn);
        NUDDC_EXPECT_FALSE(r.isInfo);
    }

    /* 2e. Swapped custom DPC #3 + ASIO #1 (target #1 and live #1) -> Healthy */
    {
        const CpuTopologyDiagResult r = EvaluateCpuTopologyDiag(hybridUnparked, 1U, true, 1U, false, 3U);
        NUDDC_EXPECT_EQ(r.status, CpuTopologyDiagStatus::Healthy);
        NUDDC_EXPECT_FALSE(r.isWarn);
        NUDDC_EXPECT_FALSE(r.isInfo);
    }

    /* 2f. 2-bit split (DPC #1 + target #2 + live unparked P-Core #3) -> Healthy */
    {
        const CpuTopologyDiagResult r = EvaluateCpuTopologyDiag(hybridUnparked, 2U, true, 3U, false, 1U);
        NUDDC_EXPECT_EQ(r.status, CpuTopologyDiagStatus::Healthy);
        NUDDC_EXPECT_FALSE(r.isWarn);
        NUDDC_EXPECT_FALSE(r.isInfo);
    }

    /* 2g. Uniform 8-CPU system with custom DPC #3 */
    {
        CpuTopologySnapshot uniform8{};
        uniform8.cpuSetQueryOk    = true;
        uniform8.affinityOk       = true;
        uniform8.isHybrid         = false;
        uniform8.logicalCpuCount  = 8U;
        uniform8.pCoreMask        = 0xFFULL;
        uniform8.procAffinityMask = 0xFFULL;
        uniform8.sysAffinityMask  = 0xFFULL;

        const CpuTopologyDiagResult rWarn = EvaluateCpuTopologyDiag(uniform8, 2U, true, 3U, false, 3U);
        NUDDC_EXPECT_EQ(rWarn.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
        NUDDC_EXPECT_TRUE(rWarn.isWarn);
        NUDDC_EXPECT_TRUE(isPureAscii(rWarn.summary));

        const CpuTopologyDiagResult rOk = EvaluateCpuTopologyDiag(uniform8, 2U, true, 2U, false, 3U);
        NUDDC_EXPECT_EQ(rOk.status, CpuTopologyDiagStatus::Healthy);
        NUDDC_EXPECT_FALSE(rOk.isWarn);

        /* Generic public edition default target=auto (NUDDC_CPU_UNCHANGED): idle Healthy, live DPC collision WARN */
        const CpuTopologyDiagResult rAutoIdle = EvaluateCpuTopologyDiag(uniform8, NUDDC_CPU_UNCHANGED, false, 0U, false, 3U);
        NUDDC_EXPECT_EQ(rAutoIdle.status, CpuTopologyDiagStatus::Healthy);
        NUDDC_EXPECT_FALSE(rAutoIdle.isWarn);
        NUDDC_EXPECT_TRUE(isPureAscii(rAutoIdle.summary));

        const CpuTopologyDiagResult rAutoCol = EvaluateCpuTopologyDiag(uniform8, NUDDC_CPU_UNCHANGED, true, 3U, false, 3U);
        NUDDC_EXPECT_EQ(rAutoCol.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
        NUDDC_EXPECT_TRUE(rAutoCol.isWarn);
        NUDDC_EXPECT_TRUE(isPureAscii(rAutoCol.summary));
    }

    /* 2h. 2-CPU uniform system MUST NEVER false-warn on live CPU #1 (logicalCpuCount < 3) */
    {
        CpuTopologySnapshot uniform2{};
        uniform2.cpuSetQueryOk    = true;
        uniform2.affinityOk       = true;
        uniform2.isHybrid         = false;
        uniform2.logicalCpuCount  = 2U;
        uniform2.pCoreMask        = 0x3ULL;
        uniform2.procAffinityMask = 0x3ULL;
        uniform2.sysAffinityMask  = 0x3ULL;

        const CpuTopologyDiagResult r = EvaluateCpuTopologyDiag(uniform2, 1U, true, 1U, false, 1U);
        NUDDC_EXPECT_EQ(r.status, CpuTopologyDiagStatus::Healthy);
        NUDDC_EXPECT_FALSE(r.isWarn);
    }

    /* 2i. Generic unpinned PC (expectedDpcCore == NUDDC_CPU_UNCHANGED) & DPC-on-#0 & 3-CPU preferCpu */
    {
        CpuTopologySnapshot uniform8{};
        uniform8.cpuSetQueryOk    = true;
        uniform8.affinityOk       = true;
        uniform8.isHybrid         = false;
        uniform8.logicalCpuCount  = 8U;
        uniform8.pCoreMask        = 0xFFULL;
        uniform8.procAffinityMask = 0xFFULL;
        uniform8.sysAffinityMask  = 0xFFULL;

        /* Unpinned generic PC: target #1 idle MUST NOT false-warn */
        const CpuTopologyDiagResult rUnpinned1 =
            EvaluateCpuTopologyDiag(uniform8, 1U, false, 0U, false, NUDDC_CPU_UNCHANGED);
        NUDDC_EXPECT_EQ(rUnpinned1.status, CpuTopologyDiagStatus::Healthy);
        NUDDC_EXPECT_FALSE(rUnpinned1.isWarn);

        /* Unpinned generic PC: target #0 & live #0 MUST warn cleanly WITHOUT '#4294967295' */
        const CpuTopologyDiagResult rUnpinnedTarget0 =
            EvaluateCpuTopologyDiag(uniform8, 0U, false, 0U, false, NUDDC_CPU_UNCHANGED);
        NUDDC_EXPECT_EQ(rUnpinnedTarget0.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
        NUDDC_EXPECT_TRUE(rUnpinnedTarget0.isWarn);
        NUDDC_EXPECT_TRUE(isPureAscii(rUnpinnedTarget0.summary));
        NUDDC_EXPECT_TRUE(rUnpinnedTarget0.summary.find("4294967295") == std::string::npos);

        const CpuTopologyDiagResult rUnpinnedLive0 =
            EvaluateCpuTopologyDiag(uniform8, NUDDC_CPU_UNCHANGED, true, 0U, false, NUDDC_CPU_UNCHANGED);
        NUDDC_EXPECT_EQ(rUnpinnedLive0.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
        NUDDC_EXPECT_TRUE(rUnpinnedLive0.isWarn);
        NUDDC_EXPECT_TRUE(isPureAscii(rUnpinnedLive0.summary));
        NUDDC_EXPECT_TRUE(rUnpinnedLive0.summary.find("4294967295") == std::string::npos);

        /* Observed xHCI DPC on CPU #0: MUST NOT emit duplicate '#0/#0' */
        const CpuTopologyDiagResult rDpc0Target0 =
            EvaluateCpuTopologyDiag(uniform8, 0U, false, 0U, false, 0U);
        NUDDC_EXPECT_EQ(rDpc0Target0.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
        NUDDC_EXPECT_TRUE(rDpc0Target0.isWarn);
        NUDDC_EXPECT_TRUE(rDpc0Target0.summary.find("#0/#0") == std::string::npos);

        const CpuTopologyDiagResult rDpc0Live0 =
            EvaluateCpuTopologyDiag(uniform8, NUDDC_CPU_UNCHANGED, true, 0U, false, 0U);
        NUDDC_EXPECT_EQ(rDpc0Live0.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
        NUDDC_EXPECT_TRUE(rDpc0Live0.isWarn);
        NUDDC_EXPECT_TRUE(rDpc0Live0.summary.find("#0/#0") == std::string::npos);

        /* 3-CPU system with expectedDpcCore == 2 MUST recommend valid CPU #1 (NOT non-existent #3) */
        CpuTopologySnapshot uniform3{};
        uniform3.cpuSetQueryOk    = true;
        uniform3.affinityOk       = true;
        uniform3.isHybrid         = false;
        uniform3.logicalCpuCount  = 3U;
        uniform3.pCoreMask        = 0x7ULL;
        uniform3.procAffinityMask = 0x7ULL;
        uniform3.sysAffinityMask  = 0x7ULL;

        const CpuTopologyDiagResult r3Cpu = EvaluateCpuTopologyDiag(uniform3, 2U, false, 0U, false, 2U);
        NUDDC_EXPECT_EQ(r3Cpu.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
        NUDDC_EXPECT_TRUE(r3Cpu.isWarn);
        NUDDC_EXPECT_TRUE(r3Cpu.summary.find("prefer CPU #1") != std::string::npos);
        NUDDC_EXPECT_TRUE(r3Cpu.summary.find("prefer CPU #3") == std::string::npos);
    }

    /* 2j. S345 audit regressions: 1/2-CPU ClassifyLiveAsioCpuDiag, pending vs invalid, 64-CPU non-truncation,
     *     affinityOk==false out-of-range targets, parked/E-Core-aware preferCpu, and live snapshot smoke */
    {
        /* #2: 1-CPU / 2-CPU ClassifyLiveAsioCpuDiag matches EvaluateCpuTopologyDiag (no false WARN) */
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 0U, 0U, 0U, 1U), AsioCpuDiagSeverity::Ok);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 0U, NUDDC_CPU_UNCHANGED, 0U, 1U), AsioCpuDiagSeverity::Ok);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 1U, 1U, 1U, 2U), AsioCpuDiagSeverity::Ok);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 1U, NUDDC_CPU_UNCHANGED, 1U, 2U), AsioCpuDiagSeverity::Ok);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 0U, NUDDC_CPU_UNCHANGED, 1U, 2U), AsioCpuDiagSeverity::Ok);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 0U, 1U, 1U, 2U), AsioCpuDiagSeverity::Info);
        /* Corrupt CPU >= 64 MUST still WARN even on 2-CPU host; pending sentinel stays Ok */
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 64U, 1U, 1U, 2U), AsioCpuDiagSeverity::Warn);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, NUDDC_CPU_UNCHANGED, 1U, 1U, 2U), AsioCpuDiagSeverity::Ok);
        /* >=3 CPUs (and default 0U) keep strict collision WARN */
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 0U, NUDDC_CPU_UNCHANGED, 1U, 3U), AsioCpuDiagSeverity::Warn);
        NUDDC_EXPECT_EQ(ClassifyLiveAsioCpuDiag(true, true, 1U, 1U, 1U, 3U), AsioCpuDiagSeverity::Warn);

        /* #4: 64-CPU Hybrid with 12 E-L2 clusters + contiguous parked #8-#63 -> coalesced, capped (+4 more), zero truncation */
        CpuTopologySnapshot hybrid64{};
        hybrid64.cpuSetQueryOk    = true;
        hybrid64.cacheQueryOk     = true;
        hybrid64.affinityOk       = true;
        hybrid64.isHybrid         = true;
        hybrid64.logicalCpuCount  = 64U;
        hybrid64.pCoreMask        = 0x00000000000000FFULL;
        hybrid64.eCoreMask        = 0xFFFFFFFFFFFFFF00ULL;
        hybrid64.parkedMask       = 0xFFFFFFFFFFFFFF00ULL; /* CPUs #8..#63 */
        hybrid64.procAffinityMask = 0xFFFFFFFFFFFFFFFFULL;
        hybrid64.sysAffinityMask  = 0xFFFFFFFFFFFFFFFFULL;
        for (uint32_t c = 0U; c < 12U; ++c) {
            hybrid64.eCoreL2Clusters.push_back(0xFULL << (8U + c * 4U));
        }
        hybrid64.totalL2Clusters = 20U;

        const CpuTopologyDiagResult r64 = EvaluateCpuTopologyDiag(hybrid64, 2U, true, 2U, false, 1U);
        NUDDC_EXPECT_EQ(r64.status, CpuTopologyDiagStatus::Healthy);
        NUDDC_EXPECT_FALSE(r64.isWarn);
        NUDDC_EXPECT_TRUE(isPureAscii(r64.summary));
        NUDDC_EXPECT_TRUE(r64.summary.find("(+4 more)") != std::string::npos);
        NUDDC_EXPECT_TRUE(r64.summary.find("| parked: #8-#63, avoided)") != std::string::npos);
        NUDDC_EXPECT_TRUE(r64.summary.find("Target=CPU #2 (unparked P-Core) | Live=CPU #2.") != std::string::npos);

        /* #4 worst-case adversarial: 16 E-L2 clusters + checkerboard 31 isolated parked CPUs + longest CLI ProcMask tail */
        CpuTopologySnapshot hybrid64Worst = hybrid64;
        hybrid64Worst.eCoreL2Clusters.clear();
        for (uint32_t c = 0U; c < 14U; ++c) {
            hybrid64Worst.eCoreL2Clusters.push_back(0xFULL << (8U + c * 4U));
        }
        hybrid64Worst.eCoreL2Clusters.push_back(0xF000000000000000ULL | 0x100ULL);
        hybrid64Worst.eCoreL2Clusters.push_back(0xF000000000000000ULL | 0x200ULL);
        hybrid64Worst.parkedMask       = 0xAAAAAAAAAAAAAAA8ULL; /* #3, #5, #7, ..., #63 (31 non-adjacent CPUs; #2 unparked) */
        hybrid64Worst.procAffinityMask = 0xFFFFFFFFFFFFFFF0ULL; /* Excludes target #2 -> longest Step 6 message */

        const CpuTopologyDiagResult r64Worst = EvaluateCpuTopologyDiag(hybrid64Worst, 2U, true, 2U, false, 1U);
        NUDDC_EXPECT_EQ(r64Worst.status, CpuTopologyDiagStatus::CliShellMaskExcluded);
        NUDDC_EXPECT_TRUE(r64Worst.isInfo);
        NUDDC_EXPECT_FALSE(r64Worst.isWarn);
        NUDDC_EXPECT_TRUE(isPureAscii(r64Worst.summary));
        NUDDC_EXPECT_TRUE(r64Worst.summary.find("(+8 more)") != std::string::npos);
        NUDDC_EXPECT_TRUE(r64Worst.summary.find(", avoided)") != std::string::npos);
        NUDDC_EXPECT_TRUE(r64Worst.summary.find("inside player process).") != std::string::npos);

        /* #4 mixed single + range coalescing (#3, #5-#7, #10) */
        CpuTopologySnapshot mixedParked = hybridUnparked;
        mixedParked.parkedMask = (1ULL << 3) | (1ULL << 5) | (1ULL << 6) | (1ULL << 7) | (1ULL << 10);
        const CpuTopologyDiagResult rMixed = EvaluateCpuTopologyDiag(mixedParked, 2U, false, 0U, false, 1U);
        NUDDC_EXPECT_EQ(rMixed.status, CpuTopologyDiagStatus::Healthy);
        NUDDC_EXPECT_TRUE(rMixed.summary.find("| parked: #3, #5-#7, #10, avoided)") != std::string::npos);

        /* #5: affinityOk == false (multi-group >64 CPU host) + target >= 64 or target >= logicalCpuCount -> WARN */
        {
            CpuTopologySnapshot multiGrp{};
            multiGrp.cpuSetQueryOk    = true;
            multiGrp.affinityOk       = false;
            multiGrp.logicalCpuCount  = 64U;
            multiGrp.pCoreMask        = 0xFFFFFFFFFFFFFFFFULL;
            multiGrp.procAffinityMask = 0ULL;
            multiGrp.sysAffinityMask  = 0ULL;

            const CpuTopologyDiagResult r70 = EvaluateCpuTopologyDiag(multiGrp, 70U, false, 0U, false, NUDDC_CPU_UNCHANGED);
            NUDDC_EXPECT_EQ(r70.status, CpuTopologyDiagStatus::TargetUnavailableInSystem);
            NUDDC_EXPECT_TRUE(r70.isWarn);
            NUDDC_EXPECT_TRUE(isPureAscii(r70.summary));
            NUDDC_EXPECT_TRUE(r70.summary.find("CPU #70") != std::string::npos);
            NUDDC_EXPECT_TRUE(r70.summary.find("0..63") != std::string::npos);
            NUDDC_EXPECT_TRUE(r70.summary.find("SysMask=0x0") == std::string::npos);

            /* logicalCpuCount == 0 with target >= 64 still warns cleanly */
            CpuTopologySnapshot zeroMeta = multiGrp;
            zeroMeta.logicalCpuCount = 0U;
            const CpuTopologyDiagResult r64Oor = EvaluateCpuTopologyDiag(zeroMeta, 64U, false, 0U, false, NUDDC_CPU_UNCHANGED);
            NUDDC_EXPECT_EQ(r64Oor.status, CpuTopologyDiagStatus::TargetUnavailableInSystem);
            NUDDC_EXPECT_TRUE(r64Oor.isWarn);

            /* affinityOk == false with logicalCpuCount == 16 and target == 20 -> WARN */
            CpuTopologySnapshot noAff16{};
            noAff16.cpuSetQueryOk   = true;
            noAff16.affinityOk      = false;
            noAff16.logicalCpuCount = 16U;
            noAff16.pCoreMask       = 0xFFFFULL;
            const CpuTopologyDiagResult r20 = EvaluateCpuTopologyDiag(noAff16, 20U, false, 0U, false, NUDDC_CPU_UNCHANGED);
            NUDDC_EXPECT_EQ(r20.status, CpuTopologyDiagStatus::TargetUnavailableInSystem);
            NUDDC_EXPECT_TRUE(r20.isWarn);
            NUDDC_EXPECT_TRUE(isPureAscii(r20.summary));
            NUDDC_EXPECT_TRUE(r20.summary.find("16 CPUs") != std::string::npos);
        }

        /* #7: Parked / E-Core / DPC-aware preferCpu in BOTH Step 4 (E-Core) and Step 5 (OS/xHCI collision) */
        {
            /* Step 4: #2 is parked dark P-Core -> prefer unparked P-Core #3 */
            CpuTopologySnapshot parked2 = hybridUnparked;
            parked2.parkedMask = (1ULL << 2);
            const CpuTopologyDiagResult rStep4Parked2 = EvaluateCpuTopologyDiag(parked2, 4U, false, 0U, false, 1U);
            NUDDC_EXPECT_EQ(rStep4Parked2.status, CpuTopologyDiagStatus::TargetOnECore);
            NUDDC_EXPECT_TRUE(rStep4Parked2.isWarn);
            NUDDC_EXPECT_TRUE(rStep4Parked2.summary.find("prefer unparked P-Core #3") != std::string::npos);

            /* Step 4: expectedDpcCore == 2 -> prefer unparked P-Core #3 (not DPC #2!) */
            const CpuTopologyDiagResult rStep4Dpc2 = EvaluateCpuTopologyDiag(hybridUnparked, 4U, false, 0U, false, 2U);
            NUDDC_EXPECT_EQ(rStep4Dpc2.status, CpuTopologyDiagStatus::TargetOnECore);
            NUDDC_EXPECT_TRUE(rStep4Dpc2.isWarn);
            NUDDC_EXPECT_TRUE(rStep4Dpc2.summary.find("prefer unparked P-Core #3") != std::string::npos);

            /* Step 4: #2 & #3 both parked, DPC=#0 -> falls back to unparked P-Core #1 */
            CpuTopologySnapshot parked23 = hybridUnparked;
            parked23.parkedMask = (1ULL << 2) | (1ULL << 3);
            const CpuTopologyDiagResult rStep4Fallback1 = EvaluateCpuTopologyDiag(parked23, 4U, false, 0U, false, 0U);
            NUDDC_EXPECT_EQ(rStep4Fallback1.status, CpuTopologyDiagStatus::TargetOnECore);
            NUDDC_EXPECT_TRUE(rStep4Fallback1.summary.find("prefer unparked P-Core #1") != std::string::npos);

            /* Step 5: 4-CPU + DPC=#2 -> prefer CPU #3 intact */
            CpuTopologySnapshot uniform4{};
            uniform4.cpuSetQueryOk    = true;
            uniform4.affinityOk       = true;
            uniform4.isHybrid         = false;
            uniform4.logicalCpuCount  = 4U;
            uniform4.pCoreMask        = 0xFULL;
            uniform4.procAffinityMask = 0xFULL;
            uniform4.sysAffinityMask  = 0xFULL;
            const CpuTopologyDiagResult r4CpuDpc2 = EvaluateCpuTopologyDiag(uniform4, 2U, false, 0U, false, 2U);
            NUDDC_EXPECT_EQ(r4CpuDpc2.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
            NUDDC_EXPECT_TRUE(r4CpuDpc2.isWarn);
            NUDDC_EXPECT_TRUE(r4CpuDpc2.summary.find("prefer CPU #3") != std::string::npos);

            /* Step 5: Hybrid P=0..3 with #3 parked + DPC=#2 -> skips parked #3 & E-Cores, picks #1 */
            CpuTopologySnapshot parked3 = hybridUnparked;
            parked3.parkedMask = (1ULL << 3);
            const CpuTopologyDiagResult rStep5Parked3 = EvaluateCpuTopologyDiag(parked3, 2U, false, 0U, false, 2U);
            NUDDC_EXPECT_EQ(rStep5Parked3.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
            NUDDC_EXPECT_TRUE(rStep5Parked3.isWarn);
            NUDDC_EXPECT_TRUE(rStep5Parked3.summary.find("prefer CPU #1") != std::string::npos);

            /* Step 5: Hybrid P=0..7 with #2&#3 parked + DPC=#1 -> picks unparked P-Core #4 */
            CpuTopologySnapshot hybridP8{};
            hybridP8.cpuSetQueryOk    = true;
            hybridP8.affinityOk       = true;
            hybridP8.isHybrid         = true;
            hybridP8.logicalCpuCount  = 12U;
            hybridP8.pCoreMask        = 0x0FFULL;
            hybridP8.eCoreMask        = 0xF00ULL;
            hybridP8.parkedMask       = (1ULL << 2) | (1ULL << 3);
            hybridP8.procAffinityMask = 0xFFFULL;
            hybridP8.sysAffinityMask  = 0xFFFULL;
            const CpuTopologyDiagResult rStep5Pick4 = EvaluateCpuTopologyDiag(hybridP8, 1U, false, 0U, false, 1U);
            NUDDC_EXPECT_EQ(rStep5Pick4.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
            NUDDC_EXPECT_TRUE(rStep5Pick4.summary.find("prefer CPU #4") != std::string::npos);

            /* Step 5: Hybrid P=0..1, E=2..7 + DPC=#0 -> picks P-Core #1 (never recommends E-Core #2) */
            CpuTopologySnapshot hybridP2{};
            hybridP2.cpuSetQueryOk    = true;
            hybridP2.affinityOk       = true;
            hybridP2.isHybrid         = true;
            hybridP2.logicalCpuCount  = 8U;
            hybridP2.pCoreMask        = 0x03ULL;
            hybridP2.eCoreMask        = 0xFCULL;
            hybridP2.procAffinityMask = 0xFFULL;
            hybridP2.sysAffinityMask  = 0xFFULL;
            const CpuTopologyDiagResult rStep5NoECore = EvaluateCpuTopologyDiag(hybridP2, 0U, false, 0U, false, 0U);
            NUDDC_EXPECT_EQ(rStep5NoECore.status, CpuTopologyDiagStatus::TargetCollidesOsOrXhci);
            NUDDC_EXPECT_TRUE(rStep5NoECore.summary.find("prefer CPU #1") != std::string::npos);
        }

        /* #5/#10: Read-only host smoke check for QueryCpuTopologySnapshot */
        {
            const CpuTopologySnapshot liveTopo = QueryCpuTopologySnapshot();
            NUDDC_EXPECT_TRUE(liveTopo.logicalCpuCount > 0U && liveTopo.logicalCpuCount <= 64U);
        }
    }
}

NUDDC_TEST_MAIN("test_ctl_core")
