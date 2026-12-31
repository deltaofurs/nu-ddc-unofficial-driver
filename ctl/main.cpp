/* SPDX-License-Identifier: GPL-3.0-only */
#include <windows.h>
#include <cfgmgr32.h>

#include "ctl_core.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using namespace nuddc;

constexpr char    kCtlVersionStr[]   = "1.2.6.0";
constexpr wchar_t kRegSubKey[]       = L"Software\\NuddcUnofficial";
constexpr wchar_t kRegPrefBufValue[] = L"PreferredBufferFrames";
constexpr wchar_t kRegNoMmcssValue[] = L"NoMmcssDedicatedCore";
constexpr wchar_t kAsioClsidRegKey[] = L"SOFTWARE\\Classes\\CLSID\\" NUDDC_ASIO_CLSID_STR L"\\InprocServer32";

inline bool Eq(const char* a, const char* b) noexcept {
    return std::strcmp(a, b) == 0;
}

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT) {
        SignalCancelRequested();
        return TRUE;
    }
    if (ctrlType == CTRL_CLOSE_EVENT ||
        ctrlType == CTRL_LOGOFF_EVENT ||
        ctrlType == CTRL_SHUTDOWN_EVENT) {
        SignalCancelRequested();
        /* Allow main thread's RAII guard to restore TelemetryMode before exit. */
        WaitForCleanupGuard(3000U);
        return TRUE;
    }
    return FALSE;
}

bool ReadHkcuDwordValue(const wchar_t* valueName,
                        bool& outExists,
                        uint32_t& outVal,
                        std::string& outError) {
    outExists = false;
    outVal    = 0U;
    outError.clear();

    HKEY hKey = nullptr;
    const LONG openRes = RegOpenKeyExW(
        HKEY_CURRENT_USER,
        kRegSubKey,
        0,
        KEY_QUERY_VALUE,
        &hKey);
    if (openRes == ERROR_FILE_NOT_FOUND) {
        return true;
    }
    if (openRes != ERROR_SUCCESS) {
        outError = "RegOpenKeyExW(HKCU\\Software\\NuddcUnofficial) failed: " +
                   NuddcClient::FormatWin32Error(static_cast<DWORD>(openRes));
        return false;
    }

    DWORD valueType = 0;
    DWORD data      = 0;
    DWORD dataSize  = sizeof(data);
    const LONG queryRes = RegQueryValueExW(
        hKey,
        valueName,
        nullptr,
        &valueType,
        reinterpret_cast<LPBYTE>(&data),
        &dataSize);
    RegCloseKey(hKey);

    if (queryRes == ERROR_FILE_NOT_FOUND) {
        return true;
    }
    if (queryRes != ERROR_SUCCESS) {
        outError = "RegQueryValueExW(" + WideToUtf8(valueName) + ") failed: " +
                   NuddcClient::FormatWin32Error(static_cast<DWORD>(queryRes));
        return false;
    }
    if (valueType != REG_DWORD || dataSize != sizeof(DWORD)) {
        outError = "Registry value " + WideToUtf8(valueName) + " is not a REG_DWORD.";
        return false;
    }

    outExists = true;
    outVal    = static_cast<uint32_t>(data);
    return true;
}

bool ReadPreferredBufferFrames(bool& outExists, uint32_t& outFrames, std::string& outError) {
    return ReadHkcuDwordValue(kRegPrefBufValue, outExists, outFrames, outError);
}

bool WritePreferredBufferFrames(uint32_t frames, std::string& outError) {
    if (!IsValidPreferredBufferFrames(frames)) {
        outError = "PreferredBufferFrames must be 0 (auto), 1 (harmonic), 2 (harmonic-long), or a multiple of 8 in 64..8192.";
        return false;
    }

    HKEY hKey = nullptr;
    const LONG createRes = RegCreateKeyExW(
        HKEY_CURRENT_USER,
        kRegSubKey,
        0,
        nullptr,
        REG_OPTION_NON_VOLATILE,
        KEY_SET_VALUE,
        nullptr,
        &hKey,
        nullptr);
    if (createRes != ERROR_SUCCESS) {
        outError = "RegCreateKeyExW(HKCU\\Software\\NuddcUnofficial) failed: " +
                   NuddcClient::FormatWin32Error(static_cast<DWORD>(createRes));
        return false;
    }

    const DWORD data = static_cast<DWORD>(frames);
    const LONG setRes = RegSetValueExW(
        hKey,
        kRegPrefBufValue,
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&data),
        sizeof(data));
    RegCloseKey(hKey);

    if (setRes != ERROR_SUCCESS) {
        outError = "RegSetValueExW(PreferredBufferFrames) failed: " +
                   NuddcClient::FormatWin32Error(static_cast<DWORD>(setRes));
        return false;
    }
    return true;
}

void PrintUsage() {
    std::printf(
        "NU-DDC Unofficial Driver Control & Diagnostics CLI (nuddc-ctl v%s)\n"
        "\n"
        "Usage:\n"
        "  nuddc-ctl [--device N] <command> [options]\n"
        "  nuddc-ctl --version\n"
        "\n"
        "Commands:\n"
        "  caps\n"
        "      Show edition (ASIO-Only/Hybrid), USB topology, ChainedMdls, Alt caps, and FU guard.\n"
        "  stats [--watch [<ms>]] [--reset]\n"
        "      Show live owner (NONE/ASIO/WASAPI), XRUN, Zero-Copy DMA, <4GB DMA,\n"
        "      Feedback, DPC timing, CPU core, live ASIO runtime (IOCTL 0x808), ExtFlags, and tuning.\n"
        "      --watch acquires a crash-safe FileObject TelemetryLease (auto-releases on exit).\n"
        "  tune [options]\n"
        "      Live-update driver tuning without stopping playback:\n"
        "        --urb 1|2|4|8|16              Isoch OUT URB length (ms; 16ms <=192kHz, 8ms 352.8/384kHz)\n"
        "        --queue 2..6                  In-flight OUT URB queue count\n"
        "        --zerocopy 0|1                0=Copy DmaBuf, 1=True Zero-Copy Partial-MDL\n"
        "        --fb-urb 0|4|8|16             Feedback IN URB ms (0=auto: 16ms <=384kHz)\n"
        "        --fb-align 0|1                0=ASAP, 1=Explicit StartFrame phase align\n"
        "        --fb-filter legacy|ultra-pure Feedback IIR mode (1st vs Q16.48 Hampel+2nd)\n"
        "        --fb-sparse 0|1               Sparse 1-pkt 16ms FB IN (62.5Hz wire tokens)\n"
        "        --chained-mdl 0|1             Chained Partial-MDL wrap (100%% Zero-Copy)\n"
        "        --ppm-cache 0|1               Per-rate converged crystal ppm seed cache\n"
        "        --preroll 0..%u              Rate-change-only digital-zero pre-roll (ms)\n"
        "        --pacing ds|simple|blk16      Packet length pacing algorithm\n"
        "        --capture 1..16               Feedback capture window (valid packets)\n"
        "        --k 0..%u                      Feedback IIR shift k (2^-k)\n"
        "        --start explicit|asap         Isoch StartFrame mode\n"
        "        --margin 2..16                Explicit StartFrame lead margin (ms)\n"
        "        --asio-cpu <0..N|auto|default|keep> Target ASIO worker logical CPU (auto=OS scheduler, keep=preserve)\n"
        "        --simd sse2|avx2|sse2-nt|no-simd|no-simd-nt Live ASIO interleave SIMD mode\n"
        "        --batch 1|2|4|8               ASIO batch refill hysteresis (1x/2x/4x/8x; playback-only, DAW not recommended)\n"
        "        --telem 0|1                   0=Silent telemetry (default), 1=Full\n"
        "  preset <ultra-quiet|balanced|low-latency|compat> [--save-buffer] [--keep-telemetry]\n"
        "      Apply a complete tuning profile in one glitchless live update.\n"
        "      Pass --save-buffer to also persist recommended ASIO buffer to HKCU.\n"
        "      Pass --keep-telemetry to preserve current kernel TelemetryMode (0/1).\n"
        "  buffer [--show] [--frames <auto|harmonic|harmonic-long|64..8192>]\n"
        "      Read or write HKCU\\Software\\NuddcUnofficial\\PreferredBufferFrames\n"
        "      (multiples of 8; shared across x64/x86 ASIO DLLs without UAC).\n"
        "  diag\n"
        "      Comprehensive health check (PnP version, IOCTL 0x807/0x808, COM/*.old.*, idle\n"
        "      xHCI/IRQ/SS audit, topology, FU guard, <4GB DMA, Sparse FB, CrystalLock, CPU, DPC).\n"
        "  snapshot\n"
        "      Combined caps + stats + diag output in a single process / single device handle.\n",
        kCtlVersionStr,
        static_cast<unsigned>(NUDDC_MAX_PREROLL_MS),
        static_cast<unsigned>(NUDDC_MAX_IIR_SHIFT_K));
}

void PrintClampedNote(uint32_t clampedFlags) {
    if (clampedFlags == 0U) {
        return;
    }
    const uint32_t featureOnlyMask = NUDDC_CLAMP_PACING_MODE | NUDDC_CLAMP_ZERO_COPY;
    const char* reason = ((clampedFlags & NUDDC_CLAMP_WAVERT_BUFFER) != 0U)
        ? "WaveRT buffer period / safety limit"
        : (((clampedFlags & ~featureOnlyMask) == 0U)
            ? "feature compatibility auto-adjustment"
            : "XMOS FIFO / format safety limit");
    std::printf("[NOTE] Driver clamped parameter(s): %s (%s).\n",
                ClampedFlagsToString(clampedFlags).c_str(),
                reason);
}

std::string FormatBatchSummaryForDisplay(const NUDDC_TUNING_PARAMS& t,
                                         uint32_t sampleRateHz = 0U,
                                         const NUDDC_ASIO_INFO_OUT* liveAsio = nullptr,
                                         const bool* preReadHasPrefBuf = nullptr,
                                         uint32_t preReadPrefBufFrames = 0U) {
    /* [C5] Skip HKCU registry read (and delay-loaded advapi32.dll) when Batch == 1x or idle (rate == 0). */
    const uint32_t reqMult = NUDDC_ASIO_BATCH_CODE_TO_MULT(NUDDC_EXT_GET_BATCH_CODE(t.ExtFlags));
    if (reqMult <= 1U || sampleRateHz == 0U) {
        return FormatAsioBatchSummary(t, sampleRateHz, false, 0U);
    }
    if (liveAsio != nullptr &&
        (liveAsio->Flags & NUDDC_ASIO_INFO_FLAG_SHM_MAPPED) != 0U &&
        liveAsio->AsioBufferFrames > 0U &&
        liveAsio->RingCapacityFrames > 0U) {
        const uint32_t rateForBatch = (sampleRateHz > 0U) ? sampleRateHz : liveAsio->SampleRateHz;
        return FormatAsioBatchSummaryLive(
            t, rateForBatch, liveAsio->AsioBufferFrames, liveAsio->RingCapacityFrames);
    }
    bool hasPrefBuf = false;
    uint32_t prefBufFrames = 0U;
    if (preReadHasPrefBuf != nullptr) {
        hasPrefBuf = *preReadHasPrefBuf;
        prefBufFrames = preReadPrefBufFrames;
    } else {
        std::string regErr;
        (void)ReadPreferredBufferFrames(hasPrefBuf, prefBufFrames, regErr);
    }
    return FormatAsioBatchSummary(t, sampleRateHz, hasPrefBuf, prefBufFrames);
}

void PrintTuningSummary(const NUDDC_TUNING_PARAMS& t,
                        uint32_t sampleRateHz = 0U,
                        const NUDDC_ASIO_INFO_OUT* liveAsio = nullptr) {
    const std::string batchSummary = FormatBatchSummaryForDisplay(t, sampleRateHz, liveAsio);

    std::printf(
        "Tuning (Gen #%u):\n"
        "  URB Length     : req %u ms -> eff %u ms\n"
        "  URB Queue      : req %u -> eff %u\n"
        "  Zero-Copy DMA  : %u%s\n"
        "  FB URB Length  : req ",
        t.TuningGeneration,
        t.UrbMs, t.EffectiveUrbMs,
        t.UrbQueueCount, t.EffectiveQueueCount,
        t.ZeroCopyMode,
        (t.ZeroCopyMode != 0U) ? " (Partial-MDL)" : " (Copy DmaBuf)");
    if (t.FbUrbMs == NUDDC_FB_URB_MS_AUTO) {
        std::printf("auto");
    } else {
        std::printf("%u ms", t.FbUrbMs);
    }
    std::printf(
        " -> eff %u ms\n"
        "  FB Phase Align : %u%s\n"
        "  FB Filter Mode : %s\n"
        "  Pacing Mode    : %s\n"
        "  FB Capture     : %u valid packets\n"
        "  FB IIR Shift k : req %u -> eff %u\n"
        "  Start Mode     : %s (margin %u ms)\n"
        "  Debug EP0 Poll : %u ms%s\n"
        "  Target ASIO CPU: ",
        t.EffectiveFbUrbMs,
        t.FbPhaseAlign,
        (t.FbPhaseAlign != 0U) ? " (Explicit aligned)" : " (ASAP)",
        FbFilterModeToString(t.FeedbackFilterMode),
        PacingModeToString(t.PacingMode),
        t.FeedbackCaptureFrames,
        t.FeedbackIirShiftK, t.EffectiveIirShiftK,
        StartModeToString(t.StartMode), t.StartMarginFrames,
        t.DebugEp0PollMs,
        (t.DebugEp0PollMs == 0U) ? " (OFF - silent)" : " (ACTIVE)");
    if (t.TargetAsioCpuIndex == NUDDC_CPU_UNCHANGED) {
        std::printf("auto (OS scheduler)\n");
    } else {
        std::printf("CPU #%u\n", t.TargetAsioCpuIndex);
    }
    std::printf(
        "  ASIO SIMD Mode : %s\n"
        "  ASIO Batch     : %s\n"
        "  Telemetry Mode : %s\n"
        "  Rate Preroll   : %u ms%s\n"
        "  Ext Flags      : 0x%04X (%s)\n"
        "  Clamped Flags  : %s\n",
        SimdModeToString(t.AsioSimdMode),
        batchSummary.c_str(),
        TelemetryModeToString(t.TelemetryMode),
        static_cast<unsigned>(t.RateChangePrerollMs),
        (t.RateChangePrerollMs == 0U) ? " (OFF)" : " (rate-change only)",
        static_cast<unsigned>(t.ExtFlags),
        ExtFlagsToString(t.ExtFlags).c_str(),
        ClampedFlagsToString(t.ClampedFlags).c_str());
}

void PrintCapsReport(const char* devicePath, const NUDDC_CAPS_OUT& caps) {
    const uint32_t abiMajor = (caps.AbiVersion >> 16) & 0xFFFFU;
    const uint32_t abiMinor = caps.AbiVersion & 0xFFFFU;
    const bool hybridEnabled = (caps.FeaturesFlags & NUDDC_FEAT_WASAPI_CHILD_ENABLED) != 0U;
    const bool ksConnected   = (caps.FeaturesFlags & NUDDC_FEAT_WASAPI_KS_CONNECTED) != 0U;

    std::printf(
        "=== WATERFALL NU-DDC Device Capabilities ===\n"
        "Path        : %s\n"
        "Edition     : %s\n"
        "ABI Version : v%u.%u (0x%08x)\n"
        "USB ID      : VID=0x%04X PID=0x%04X bcdDevice=0x%04X\n"
        "\n"
        "UAC2 Topology:\n"
        "  AC Interface    : IF %u\n"
        "  Clock Selector  : ID %u (0x%X)\n"
        "  Clock Source    : ID %u (0x%X)\n"
        "  Feature Unit    : ID %u (0x%X)\n"
        "  DFU Interface   : IF %u (Isolated / Untouched)\n"
        "\n"
        "Feature Unit Bit-Perfect Protection:\n"
        "  Raw Flags       : 0x%x\n"
        "  Verified OK     : %s\n"
        "  Unmute Applied  : %s\n"
        "  0.00 dB Applied : %s\n"
        "\n"
        "Supported Rates   : %s\n"
        "ChainedMdls       : %s\n"
        "Feature Flags     : 0x%x%s%s%s%s%s\n"
        "\n"
        "Alternate Settings (%u):\n",
        devicePath,
        hybridEnabled
            ? (ksConnected
                   ? "Hybrid (ASIO + WASAPI | KS Child: CONNECTED)"
                   : "Hybrid (ASIO + WASAPI | KS Child: NOT ATTACHED)")
            : "ASIO-Only",
        abiMajor, abiMinor, caps.AbiVersion,
        static_cast<unsigned>(caps.VendorId),
        static_cast<unsigned>(caps.ProductId),
        static_cast<unsigned>(caps.BcdDevice),
        static_cast<unsigned>(caps.AcInterfaceNumber),
        static_cast<unsigned>(caps.ClockSelectorId), static_cast<unsigned>(caps.ClockSelectorId),
        static_cast<unsigned>(caps.ClockSourceId), static_cast<unsigned>(caps.ClockSourceId),
        static_cast<unsigned>(caps.FeatureUnitId), static_cast<unsigned>(caps.FeatureUnitId),
        static_cast<unsigned>(caps.DfuInterfaceNumber),
        static_cast<unsigned>(caps.FuInitNormalized),
        ((caps.FuInitNormalized & NUDDC_FU_NORM_VERIFIED_OK) != 0U) ? "YES" : "NO",
        ((caps.FuInitNormalized & NUDDC_FU_NORM_UNMUTED) != 0U) ? "YES" : "NO",
        ((caps.FuInitNormalized & NUDDC_FU_NORM_VOL_RESET_0DB) != 0U) ? "YES" : "NO",
        SupportedRatesToString(caps.SupportedRatesMask).c_str(),
        ((caps.FeaturesFlags & NUDDC_FEAT_CHAINED_MDLS_SUPPORTED) != 0U)
            ? "SUPPORTED (100% Zero-Copy wrap)"
            : "NOT SUPPORTED (DmaBuf copy on wrap)",
        caps.FeaturesFlags,
        ((caps.FeaturesFlags & NUDDC_FEAT_V1_PCM_384K_MAX) != 0U) ? " [V1_PCM_384K_MAX]" : "",
        ((caps.FeaturesFlags & NUDDC_FEAT_DSD_RAW_ALT_DETECTED) != 0U) ? " [DSD_RAW_ALT_DETECTED]" : "",
        ((caps.FeaturesFlags & NUDDC_FEAT_WASAPI_CHILD_ENABLED) != 0U) ? " [WASAPI_CHILD_ENABLED]" : "",
        ((caps.FeaturesFlags & NUDDC_FEAT_WASAPI_KS_CONNECTED) != 0U) ? " [WASAPI_KS_CONNECTED]" : "",
        ((caps.FeaturesFlags & NUDDC_FEAT_CHAINED_MDLS_SUPPORTED) != 0U) ? " [CHAINED_MDLS_SUPPORTED]" : "",
        caps.AltCapCount);

    const uint32_t count = (caps.AltCapCount <= NUDDC_MAX_ALT_CAPS) ? caps.AltCapCount : NUDDC_MAX_ALT_CAPS;
    for (uint32_t i = 0; i < count; ++i) {
        const NUDDC_ALT_CAP& a = caps.AltCaps[i];
        std::printf(
            "  [%u] IF %u Alt %u | %s (%ubit/%uB)\n"
            "      OUT EP 0x%02X MaxPkt=%uB bInterval=%u | FB EP 0x%02X MaxPkt=%uB bInterval=%u | LockDelay=%u (units=%u)\n",
            i,
            static_cast<unsigned>(a.InterfaceNumber),
            static_cast<unsigned>(a.AltSetting),
            FormatTagToString(a.FormatTag),
            static_cast<unsigned>(a.BitResolution),
            static_cast<unsigned>(a.SubslotSize),
            static_cast<unsigned>(a.OutEpAddress),
            static_cast<unsigned>(a.OutMaxPacketSize),
            static_cast<unsigned>(a.OutEpInterval),
            static_cast<unsigned>(a.FbEpAddress),
            static_cast<unsigned>(a.FbMaxPacketSize),
            static_cast<unsigned>(a.FbEpInterval),
            static_cast<unsigned>(a.LockDelayValue),
            static_cast<unsigned>(a.LockDelayUnits));
    }
}

int CmdCaps(uint32_t deviceIndex) {
    NuddcClient client;
    std::string err;
    if (!client.Open(deviceIndex, false, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    NUDDC_CAPS_OUT caps{};
    if (!client.GetCaps(caps, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    PrintCapsReport(client.DevicePath().c_str(), caps);
    return 0;
}

void PrintStatsSnapshot(const NUDDC_STATS_OUT& s,
                        bool intervalReset,
                        const NUDDC_ASIO_INFO_OUT* liveAsio = nullptr) {
    const bool hasIntervalMinMax = (s.FbMin16_16 != 0xFFFFFFFFU && s.FbMax16_16 != 0U);
    const double fbLast = Fixed16_16ToDouble(s.FbLast16_16);
    const double fbMin = hasIntervalMinMax ? Fixed16_16ToDouble(s.FbMin16_16) : 0.0;
    const double fbMax = hasIntervalMinMax ? Fixed16_16ToDouble(s.FbMax16_16) : 0.0;
    const double fbJitter = Fixed16_16ToDouble(s.FbJitterMaxDelta16_16);
    const double fbSmooth = Fixed32_32ToDouble(s.FbSmoothed32_32);
    const double dpcAvgUs = static_cast<double>(s.DpcAvgUs_x100) / 100.0;
    const uint64_t totalOutUrbs = s.ZeroCopyUrbCount + s.CopyFallbackUrbCount;

    std::printf(
        "=== WATERFALL NU-DDC Live Stats%s ===\n"
        "Stream:\n"
        "  State          : %s | Owner: %s | Rate: %u Hz | Format: %s\n"
        "  Frames / Pkts  : %llu frames / %llu packets\n"
        "DMA & Zero-Copy:\n"
        "  Zero-Copy URBs : %llu | Copy Fallback: %llu",
        intervalReset ? " [reset]" : "",
        StreamStateToString(s.StreamState),
        StreamOwnerToString(s.StreamOwner),
        s.SampleRateHz,
        FormatTagToString(s.FormatTag),
        static_cast<unsigned long long>(s.TotalFramesSent),
        static_cast<unsigned long long>(s.TotalPacketsSent),
        static_cast<unsigned long long>(s.ZeroCopyUrbCount),
        static_cast<unsigned long long>(s.CopyFallbackUrbCount));
    if (totalOutUrbs > 0ULL) {
        const double zcPct = (100.0 * static_cast<double>(s.ZeroCopyUrbCount)) / static_cast<double>(totalOutUrbs);
        std::printf(" (%.2f%% ZC)", zcPct);
    }
    std::printf(
        "\n"
        "  Contiguous DMA : 0x%X (%s)\n"
        "XRUN & USB Errors:\n"
        "  Ring Underrun  : %u | Dropped Pkts: %u | BadStartFrame: %u\n"
        "  Last USBD Stat : 0x%08X\n"
        "Feedback (samples/uFrame):\n"
        "  Counts         : valid=%llu invalid=%u outlier=%u spike_rej=%u\n",
        s.ContiguousDmaFlags,
        ContiguousDmaFlagsToString(s.ContiguousDmaFlags).c_str(),
        s.RingUnderrunCount,
        s.DroppedPacketCount,
        s.BadStartFrameCount,
        s.LastUsbdStatus,
        static_cast<unsigned long long>(s.FeedbackValidCount),
        s.FeedbackInvalidCount,
        s.FeedbackOutlierCount,
        s.FeedbackSpikeRejectedCount);

    if (s.FeedbackValidCount > 0ULL) {
        const std::string lastPpmTag   = FormatPpmTag(fbLast, s.SampleRateHz);
        const std::string smoothPpmTag = FormatPpmTag(fbSmooth, s.SampleRateHz);
        std::printf("  Last / Smooth  : %.5f %s | smooth %.5f %s\n",
                    fbLast, lastPpmTag.c_str(),
                    fbSmooth, smoothPpmTag.c_str());
        if (hasIntervalMinMax) {
            std::printf("  Min / Max      : %.5f / %.5f | MaxDelta: %.5f\n",
                        fbMin, fbMax, fbJitter);
        } else {
            std::printf("  Min / Max      : (no samples in current interval)\n");
        }
    } else {
        std::printf("  Values         : (no valid feedback yet)\n");
    }

    const bool leaseActive = (s.CurrentTuning.ExtFlags & NUDDC_EXT_STAT_TELEM_LEASE_ACTIVE) != 0U;
    const bool effFullTelem = (s.CurrentTuning.TelemetryMode == NUDDC_TELEM_FULL) || leaseActive;

    std::printf(
        "DPC & CPU:\n"
        "  Telemetry Mode : %s%s\n"
        "  DPC Count      : %llu\n"
        "  DPC Time (us)  : last=%u | avg=%.2f | max=%u\n"
        "  Effective Core : CPU #%u | Migrations: %u | DebugEP0Polls: %u\n",
        TelemetryModeToString(s.CurrentTuning.TelemetryMode),
        leaseActive ? " [Lease Active: Full]" : "",
        static_cast<unsigned long long>(s.DpcCount),
        s.DpcLastUs,
        dpcAvgUs,
        s.DpcMaxUs,
        s.LastDpcCpuCore,
        s.CoreMigrationCount,
        s.Ep0DebugPollsSent);
    if (!effFullTelem) {
        std::printf("  [Note] Silent telemetry active (1st-DPC core captured; QPC timing/migration skipped; use --watch or --telem 1).\n");
    }
    if (liveAsio != nullptr) {
        const uint32_t reqCpu = liveAsio->RequestedAsioCpu;
        char targetCpuStr[32]{};
        if (reqCpu == NUDDC_CPU_UNCHANGED) {
            std::snprintf(targetCpuStr, sizeof(targetCpuStr), "auto");
        } else {
            std::snprintf(targetCpuStr, sizeof(targetCpuStr), "#%u", reqCpu);
        }
        if ((liveAsio->Flags & NUDDC_ASIO_INFO_FLAG_SHM_MAPPED) != 0U) {
            char activeCpuStr[32]{};
            if (liveAsio->ActiveAsioCpuIndex == NUDDC_CPU_UNCHANGED) {
                std::snprintf(activeCpuStr, sizeof(activeCpuStr), "pending");
            } else {
                std::snprintf(activeCpuStr, sizeof(activeCpuStr), "CPU #%u", liveAsio->ActiveAsioCpuIndex);
            }
            const bool noMmcssActive = (liveAsio->Flags & NUDDC_ASIO_INFO_FLAG_NO_MMCSS_ACTIVE) != 0U;
            std::printf(
                "  ASIO Runtime   : %s (target %s, %s) | Buf=%u fr | RingCap=%u fr | LowWater=%u fr | Blocks=%llu\n",
                activeCpuStr,
                targetCpuStr,
                noMmcssActive ? "NO-MMCSS" : "MMCSS",
                liveAsio->AsioBufferFrames,
                liveAsio->RingCapacityFrames,
                liveAsio->NotifyThresholdFrames,
                static_cast<unsigned long long>(liveAsio->ProducerBlocksDone));
        } else {
            std::printf("  ASIO Runtime   : idle (SHM unmapped; target %s)\n", targetCpuStr);
        }
        {
            bool nmExists = false;
            uint32_t nmVal = 0U;
            std::string nmErr;
            if (ReadHkcuDwordValue(kRegNoMmcssValue, nmExists, nmVal, nmErr)) {
                const bool optInOn    = nmExists && (nmVal == 1U);
                const bool optInBad   = nmExists && (nmVal > 1U);
                const char* liveSched =
                    ((liveAsio->Flags & NUDDC_ASIO_INFO_FLAG_SHM_MAPPED) != 0U)
                        ? (((liveAsio->Flags & NUDDC_ASIO_INFO_FLAG_NO_MMCSS_ACTIVE) != 0U)
                               ? "NO-MMCSS"
                               : "MMCSS")
                        : "idle";
                std::printf("  ASIO Scheduler : live=%s | HKCU NoMmcssDedicatedCore=%u (%s)\n",
                            liveSched,
                            nmExists ? nmVal : 0U,
                            optInOn ? "opt-in ON"
                                    : (optInBad ? "OFF - invalid value; requires 1" : "OFF"));
            }
        }
    }

    PrintTuningSummary(s.CurrentTuning, s.SampleRateHz, liveAsio);
}

int CmdStats(uint32_t deviceIndex, int argc, char* argv[]) {
    bool watch = false;
    uint32_t watchMs = 1000U;
    bool reset = false;
    std::string parseErr;

    if (!ParseStatsArgs(argc, argv, watch, watchMs, reset, parseErr)) {
        std::fprintf(stderr, "[ERR] %s\n", parseErr.c_str());
        return 1;
    }

    NuddcClient client;
    std::string err;
    /* Open write-capable handle in --watch mode so TelemetryMode=1 can be enabled & restored. */
    if (!client.Open(deviceIndex, watch, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    /*
     * Ordered RAII guards:
     *   1. cleanupScope keeps ConsoleCtrlHandler(CTRL_CLOSE_EVENT) waiting until telemGuard finishes.
     *   2. telemGuard prefers FileObject TelemetryLease (auto-released by kernel even on
     *      taskkill /f without touching ActiveTuning.TelemetryMode), with legacy SetTuningLive
     *      fallback ONLY when talking to legacy drivers returning ERROR_INVALID_FUNCTION.
     */
    CleanupScopeGuard cleanupScope;
    struct TelemetryWatchGuard {
        NuddcClient& cli;
        NUDDC_TUNING_PARAMS fallbackTuning{};
        uint32_t origTelemetryMode = NUDDC_TELEM_SILENT;
        bool leaseHeld = false;
        bool needLegacyRestore = false;

        explicit TelemetryWatchGuard(NuddcClient& c) : cli(c) {}
        TelemetryWatchGuard(const TelemetryWatchGuard&) = delete;
        TelemetryWatchGuard& operator=(const TelemetryWatchGuard&) = delete;

        ~TelemetryWatchGuard() {
            if (leaseHeld) {
                if (!cli.LastErrorWasDisconnect()) {
                    std::string relErr;
                    if (cli.SetTelemetryLease(false, relErr)) {
                        std::printf("\n[INFO] Released FileObject TelemetryLease (Silent restored).\n");
                        std::fflush(stdout);
                    }
                }
                leaseHeld = false;
                return;
            }
            if (!needLegacyRestore) {
                return;
            }
            if (cli.LastErrorWasDisconnect()) {
                std::fprintf(stderr, "\n[INFO] Device disconnected; skipping TelemetryMode restore.\n");
                return;
            }
            NUDDC_STATS_OUT latest{};
            std::string restoreErr;
            NUDDC_TUNING_PARAMS restoreReq = fallbackTuning;
            if (cli.GetStats(false, latest, restoreErr)) {
                restoreReq = latest.CurrentTuning;
            }
            restoreReq.ExtFlags = static_cast<uint16_t>(
                (restoreReq.ExtFlags & NUDDC_EXT_REQ_MASK) &
                static_cast<uint16_t>(~NUDDC_EXT_REQ_PREROLL_EXPLICIT));
            restoreReq.TelemetryMode = origTelemetryMode;
            NUDDC_TUNING_PARAMS eff{};
            if (cli.SetTuningLive(restoreReq, eff, restoreErr)) {
                std::printf("\n[INFO] Restored TelemetryMode=%s.\n",
                            TelemetryModeToString(origTelemetryMode));
                std::fflush(stdout);
            } else {
                std::fprintf(stderr, "\n[WARN] Failed to restore TelemetryMode: %s\n",
                             restoreErr.c_str());
            }
        }
    } telemGuard(client);

    if (watch) {
        NUDDC_STATS_OUT initStats{};
        if (!client.GetStats(false, initStats, err)) {
            std::fprintf(stderr, "[ERR] %s\n", err.c_str());
            return 1;
        }
        telemGuard.fallbackTuning = initStats.CurrentTuning;
        telemGuard.origTelemetryMode = initStats.CurrentTuning.TelemetryMode;
        if (initStats.CurrentTuning.TelemetryMode != NUDDC_TELEM_FULL) {
            std::string leaseErr;
            if (client.SetTelemetryLease(true, leaseErr)) {
                telemGuard.leaseHeld = true;
                std::printf("[INFO] Acquired FileObject TelemetryLease for --watch "
                            "(auto-releases on exit/Ctrl+C/crash; Silent tuning untouched).\n\n");
            } else if (client.LastWin32Error() == ERROR_INVALID_FUNCTION) {
                /* Legacy driver fallback */
                NUDDC_TUNING_PARAMS req = initStats.CurrentTuning;
                req.ExtFlags = static_cast<uint16_t>(
                    (req.ExtFlags & NUDDC_EXT_REQ_MASK) &
                    static_cast<uint16_t>(~NUDDC_EXT_REQ_PREROLL_EXPLICIT));
                req.TelemetryMode = NUDDC_TELEM_FULL;
                NUDDC_TUNING_PARAMS eff{};
                if (client.SetTuningLive(req, eff, err)) {
                    telemGuard.needLegacyRestore = true;
                    std::printf("[INFO] Temporarily enabled TelemetryMode=1 (Full, legacy fallback) for --watch "
                                "(will restore to %s on exit/Ctrl+C).\n\n",
                                TelemetryModeToString(telemGuard.origTelemetryMode));
                } else {
                    std::fprintf(stderr, "[WARN] Could not temporarily enable full telemetry: %s\n",
                                 err.c_str());
                }
            } else {
                std::fprintf(stderr, "[WARN] Could not acquire TelemetryLease: %s\n",
                             leaseErr.c_str());
            }
        }
    }

    HANDLE hCancel = watch ? GetCancelEventHandle() : nullptr;
    do {
        NUDDC_STATS_OUT stats{};
        if (!client.GetStats(reset, stats, err)) {
            std::fprintf(stderr, "[ERR] %s\n", err.c_str());
            return 1;
        }
        NUDDC_ASIO_INFO_OUT asioInfo{};
        std::string asioErr;
        const bool hasAsioInfo = client.GetAsioInfo(asioInfo, asioErr);
        PrintStatsSnapshot(stats, reset, hasAsioInfo ? &asioInfo : nullptr);
        std::fflush(stdout);
        if (watch && !g_cancelRequested.load(std::memory_order_acquire)) {
            std::printf("\n");
            std::fflush(stdout);
            if (hCancel != nullptr) {
                (void)WaitForSingleObject(hCancel, watchMs);
            } else {
                Sleep(watchMs);
            }
        }
    } while (watch && !g_cancelRequested.load(std::memory_order_acquire));

    return 0;
}

int CmdTune(uint32_t deviceIndex, int argc, char* argv[]) {
    if (argc > 0) {
        NUDDC_TUNING_PARAMS dryReq{};
        bool dryModified = false;
        bool dryAsioOnly = false;
        std::string dryErr;
        if (!ParseTuneArgs(argc, argv, dryReq, dryModified, dryAsioOnly, dryErr)) {
            std::fprintf(stderr, "[ERR] %s\n", dryErr.c_str());
            return 1;
        }
    }

    NuddcClient client;
    std::string err;
    if (!client.Open(deviceIndex, argc > 0, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    NUDDC_STATS_OUT stats{};
    if (!client.GetStats(false, stats, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    if (argc == 0) {
        NUDDC_ASIO_INFO_OUT asioInfo{};
        std::string asioErr;
        const bool hasAsioInfo = client.GetAsioInfo(asioInfo, asioErr);
        std::printf("=== Current Live Tuning (%u Hz, Owner: %s) ===\n",
                    stats.SampleRateHz, StreamOwnerToString(stats.StreamOwner));
        PrintTuningSummary(stats.CurrentTuning, stats.SampleRateHz, hasAsioInfo ? &asioInfo : nullptr);
        return 0;
    }

    NUDDC_TUNING_PARAMS req = stats.CurrentTuning;
    bool modified = false;
    bool touchedAsioOnly = false;
    std::string parseErr;
    if (!ParseTuneArgs(argc, argv, req, modified, touchedAsioOnly, parseErr)) {
        std::fprintf(stderr, "[ERR] %s\n", parseErr.c_str());
        return 1;
    }

    NUDDC_TUNING_PARAMS eff{};
    if (!client.SetTuningLive(req, eff, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    NUDDC_ASIO_INFO_OUT asioInfo{};
    std::string asioErr;
    const bool hasAsioInfo = client.GetAsioInfo(asioInfo, asioErr);

    std::printf("=== Applied Live Tuning (%u Hz, Owner: %s) ===\n",
                stats.SampleRateHz, StreamOwnerToString(stats.StreamOwner));
    PrintTuningSummary(eff, stats.SampleRateHz, hasAsioInfo ? &asioInfo : nullptr);
    if (touchedAsioOnly && stats.StreamOwner == NUDDC_OWNER_WASAPI) {
        std::printf("[NOTE] --asio-cpu / --simd / --batch are ASIO-only settings; "
                    "stored for next ASIO stream (active WASAPI playback unaffected).\n");
    }
    PrintClampedNote(eff.ClampedFlags);
    return 0;
}

int CmdPreset(uint32_t deviceIndex, int argc, char* argv[]) {
    TuningPreset preset = TuningPreset::UltraQuiet;
    bool saveBuffer = false;
    bool keepTelemetry = false;
    std::string parseErr;

    if (!ParsePresetArgs(argc, argv, preset, saveBuffer, keepTelemetry, parseErr)) {
        std::fprintf(stderr, "[ERR] %s\n", parseErr.c_str());
        return 1;
    }

    NuddcClient client;
    std::string err;
    if (!client.Open(deviceIndex, true, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    NUDDC_STATS_OUT stats{};
    if (!client.GetStats(false, stats, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    NUDDC_TUNING_PARAMS req{};
    BuildLivePresetRequest(preset, stats.SampleRateHz, stats.CurrentTuning, keepTelemetry, req);

    NUDDC_TUNING_PARAMS eff{};
    if (!client.SetTuningLive(req, eff, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    NUDDC_ASIO_INFO_OUT asioInfo{};
    std::string asioErr;
    const bool hasAsioInfo = client.GetAsioInfo(asioInfo, asioErr);

    std::printf("=== Applied Preset: %s (%u Hz, Owner: %s) ===\n",
                TuningPresetToString(preset),
                stats.SampleRateHz,
                StreamOwnerToString(stats.StreamOwner));
    PrintTuningSummary(eff, stats.SampleRateHz, hasAsioInfo ? &asioInfo : nullptr);
    PrintClampedNote(eff.ClampedFlags);

    const uint32_t recBuf = PresetRecommendedBufferFrames(preset);
    std::printf("Recommended ASIO Buffer : %s\n", PresetRecommendedBufferLabel(preset));
    if (saveBuffer) {
        if (!WritePreferredBufferFrames(recBuf, err)) {
            std::fprintf(stderr, "[ERR] Failed to save HKCU buffer setting: %s\n", err.c_str());
            return 1;
        }
        std::printf("[OK] Saved HKCU\\Software\\NuddcUnofficial\\PreferredBufferFrames = %s\n"
                    "     Restart ASIO stream (next createBuffers) for the player to adopt the buffer size.\n",
                    FormatBufferSetting(true, recBuf).c_str());
    } else {
        if (recBuf == 0U) {
            std::printf("[TIP] Pass --save-buffer or run 'nuddc-ctl buffer --frames auto' "
                        "to persist ASIO buffer size in HKCU.\n");
        } else {
            std::printf("[TIP] Pass --save-buffer or run 'nuddc-ctl buffer --frames %u' "
                        "to persist ASIO buffer size in HKCU.\n", recBuf);
        }
    }

    return 0;
}

int CmdBuffer(int argc, char* argv[]) {
    bool show = false;
    bool hasFrames = false;
    uint32_t targetFrames = 0U;

    for (int i = 0; i < argc; ++i) {
        const char* opt = argv[i];
        if (Eq(opt, "--show")) {
            show = true;
        } else if (Eq(opt, "--frames")) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "[ERR] Missing value for --frames (expected 'auto', 'harmonic', 'harmonic-long', or 64..8192 multiple of 8).\n");
                return 1;
            }
            const char* val = argv[++i];
            std::string parseErr;
            if (!ParseBufferFramesArg(val, targetFrames, parseErr)) {
                std::fprintf(stderr, "[ERR] %s\n", parseErr.c_str());
                return 1;
            }
            hasFrames = true;
        } else {
            std::fprintf(stderr, "[ERR] Unknown buffer option: %s\n", opt);
            return 1;
        }
    }

    if (!hasFrames) {
        show = true;
    }

    std::string err;
    if (hasFrames) {
        if (!WritePreferredBufferFrames(targetFrames, err)) {
            std::fprintf(stderr, "[ERR] %s\n", err.c_str());
            return 1;
        }
        std::printf(
            "=== Updated HKCU Preferred ASIO Buffer ===\n"
            "Key   : HKCU\\Software\\NuddcUnofficial\n"
            "Value : PreferredBufferFrames = %s\n"
            "Note  : Applies on next ASIO createBuffers() (x64 & x86 shared, no UAC required).\n",
            FormatBufferSetting(true, targetFrames).c_str());
    }

    if (show) {
        bool exists = false;
        uint32_t currentFrames = 0U;
        if (!ReadPreferredBufferFrames(exists, currentFrames, err)) {
            std::fprintf(stderr, "[ERR] %s\n", err.c_str());
            return 1;
        }
        std::printf(
            "=== Current HKCU Preferred ASIO Buffer ===\n"
            "Key   : HKCU\\Software\\NuddcUnofficial\n"
            "Value : PreferredBufferFrames = %s\n",
            FormatBufferSetting(exists, currentFrames).c_str());
    }

    return 0;
}

bool ReadRegSzFromKey(HKEY hKey,
                      const wchar_t* valueName,
                      std::wstring& outVal) {
    outVal.clear();
    if (hKey == nullptr) {
        return false;
    }

    wchar_t stackBuf[512];
    DWORD type = 0;
    DWORD cb = static_cast<DWORD>((sizeof(stackBuf) / sizeof(stackBuf[0]) - 1U) * sizeof(wchar_t));
    LONG rc = RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(stackBuf), &cb);
    if (rc == ERROR_SUCCESS) {
        if ((type != REG_SZ && type != REG_EXPAND_SZ) || cb < sizeof(wchar_t)) {
            return false;
        }
        const size_t nChars = static_cast<size_t>(cb / sizeof(wchar_t));
        const size_t maxIdx = (sizeof(stackBuf) / sizeof(stackBuf[0])) - 1U;
        stackBuf[(nChars < maxIdx) ? nChars : maxIdx] = L'\0';
        outVal = stackBuf;
    } else if (rc == ERROR_MORE_DATA && (type == REG_SZ || type == REG_EXPAND_SZ) && cb >= sizeof(wchar_t)) {
        std::vector<wchar_t> buf((cb / sizeof(wchar_t)) + 2U, L'\0');
        DWORD cbRead = static_cast<DWORD>((buf.size() - 1U) * sizeof(wchar_t));
        rc = RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &cbRead);
        if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
            return false;
        }
        const size_t nChars = static_cast<size_t>(cbRead / sizeof(wchar_t));
        buf[(nChars < buf.size()) ? nChars : (buf.size() - 1U)] = L'\0';
        buf.back() = L'\0';
        outVal = buf.data();
    } else {
        return false;
    }

    if (type == REG_EXPAND_SZ && !outVal.empty()) {
        wchar_t expStack[512];
        const DWORD expCap = static_cast<DWORD>(sizeof(expStack) / sizeof(expStack[0]));
        const DWORD needed = ExpandEnvironmentStringsW(outVal.c_str(), expStack, expCap);
        if (needed == 0U || needed > 32768U) {
            outVal.clear();
            return false;
        }
        if (needed <= expCap) {
            outVal.assign(expStack);
        } else {
            std::vector<wchar_t> expanded(static_cast<size_t>(needed) + 1U, L'\0');
            const DWORD written = ExpandEnvironmentStringsW(outVal.c_str(), expanded.data(), needed);
            if (written == 0U || written > needed) {
                outVal.clear();
                return false;
            }
            outVal = expanded.data();
        }
    }
    return true;
}

bool ReadRegSzLocal(HKEY root,
                    const wchar_t* subKey,
                    const wchar_t* valueName,
                    REGSAM extraFlags,
                    std::wstring& outVal) {
    outVal.clear();
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_QUERY_VALUE | extraFlags, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    const bool ok = ReadRegSzFromKey(hKey, valueName, outVal);
    RegCloseKey(hKey);
    return ok;
}

bool ReadRegDwordFromKey(HKEY hKey, const wchar_t* valueName, DWORD& outVal) {
    outVal = 0U;
    if (hKey == nullptr) {
        return false;
    }
    DWORD type = 0;
    DWORD data = 0;
    DWORD cb = sizeof(data);
    const LONG rc = RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(&data), &cb);
    if (rc != ERROR_SUCCESS || type != REG_DWORD || cb != sizeof(DWORD)) {
        return false;
    }
    outVal = data;
    return true;
}

bool QueryRegBinaryU64Open(HKEY hKey, const wchar_t* valueName, uint64_t& outVal) {
    outVal = 0ULL;
    if (hKey == nullptr) {
        return false;
    }
    uint8_t buf[64]{};
    DWORD type = 0;
    DWORD cb = static_cast<DWORD>(sizeof(buf));
    const LONG rc = RegQueryValueExW(hKey, valueName, nullptr, &type, buf, &cb);
    if (rc != ERROR_SUCCESS || type != REG_BINARY || cb == 0U || cb > sizeof(buf)) {
        return false;
    }
    const size_t nBytes = (cb < 8U) ? static_cast<size_t>(cb) : 8U;
    for (size_t b = 0U; b < nBytes; ++b) {
        outVal |= (static_cast<uint64_t>(buf[b]) << (b * 8U));
    }
    return true;
}

struct DiagEmitter {
    uint32_t warnCount = 0U;
    uint32_t errCount  = 0U;

    void Ok(const char* msg) const { std::printf("[OK]   %s\n", msg); }
    void Info(const char* msg) const { std::printf("[INFO] %s\n", msg); }
    void Warn(const char* msg) { ++warnCount; std::printf("[WARN] %s\n", msg); }
    void Fail(const char* msg) { ++errCount; std::printf("[ERR]  %s\n", msg); }
};

std::wstring ResolveAsioInstallDir() {
    std::wstring regDir;
    if (ReadRegSzLocal(HKEY_LOCAL_MACHINE, kRegSubKey, L"InstallDir", KEY_WOW64_64KEY, regDir) &&
        !regDir.empty()) {
        while (!regDir.empty() && (regDir.back() == L'\\' || regDir.back() == L'/')) {
            regDir.pop_back();
        }
        if (!regDir.empty()) {
            return regDir;
        }
    }
    wchar_t pfBuf[MAX_PATH * 2]{};
    const DWORD pfLen = GetEnvironmentVariableW(
        L"ProgramFiles", pfBuf, static_cast<DWORD>(sizeof(pfBuf) / sizeof(pfBuf[0])));
    if (pfLen > 0U && pfLen < (sizeof(pfBuf) / sizeof(pfBuf[0]))) {
        std::wstring dir(pfBuf, pfLen);
        while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) {
            dir.pop_back();
        }
        dir += L"\\NUDDC_Unofficial";
        return dir;
    }
    return L"C:\\Program Files\\NUDDC_Unofficial";
}

bool FindPresentNuDdcInstance(uint32_t deviceIndex, std::wstring& outInstId, DEVINST& outDevInst) {
    outInstId.clear();
    outDevInst = 0;

    std::vector<wchar_t> multiSz;
    ULONG listChars = 0UL;
    if (!EnumeratePresentUsbDeviceIdsW(multiSz, listChars) || multiSz.empty() || listChars <= 1UL) {
        return false;
    }

    std::vector<std::wstring> nuIds;
    if (!CollectNuDdcParentUsbDeviceIdsW(multiSz.data(), static_cast<size_t>(listChars), nuIds)) {
        return false;
    }

    std::wstring firstFallbackId;
    DEVINST firstFallbackInst = 0;
    uint32_t matchedCustomIndex = 0U;
    for (const std::wstring& id : nuIds) {
        DEVINST di = 0;
        if (CM_Locate_DevNodeW(&di, const_cast<DEVINSTID_W>(id.c_str()), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
            wchar_t svcBuf[128]{};
            ULONG svcBytes = static_cast<ULONG>(sizeof(svcBuf) - sizeof(wchar_t));
            const bool hasSvc =
                (CM_Get_DevNode_Registry_PropertyW(di, CM_DRP_SERVICE, nullptr, svcBuf, &svcBytes, 0) == CR_SUCCESS);
            svcBuf[(sizeof(svcBuf) / sizeof(svcBuf[0])) - 1U] = L'\0';
            const bool isCustom = hasSvc && ContainsAsciiCaseInsensitive(svcBuf, L"nuddc_drv");
            if (isCustom) {
                if (matchedCustomIndex == deviceIndex) {
                    outInstId = id;
                    outDevInst = di;
                    return true;
                }
                ++matchedCustomIndex;
            }
            if (firstFallbackInst == 0) {
                firstFallbackId = id;
                firstFallbackInst = di;
            }
        }
    }
    if (firstFallbackInst != 0) {
        outInstId = firstFallbackId;
        outDevInst = firstFallbackInst;
        return true;
    }
    return false;
}

int PrintDiagReport(uint32_t deviceIndex,
                    const NUDDC_CAPS_OUT& caps,
                    const NUDDC_STATS_OUT& stats,
                    bool leaseProbeOk,
                    DWORD leaseProbeWinErr,
                    const std::string& leaseProbeErr,
                    bool hasAsioInfo,
                    const NUDDC_ASIO_INFO_OUT& asioInfo,
                    DWORD asioInfoWinErr,
                    const std::string& asioInfoErr) {
    DiagEmitter emit{};
    auto ok   = [&](const char* msg) { emit.Ok(msg); };
    auto info = [&](const char* msg) { emit.Info(msg); };
    auto warn = [&](const char* msg) { emit.Warn(msg); };
    auto fail = [&](const char* msg) { emit.Fail(msg); };

    char lineBuf[512]{};

    std::printf("=== NU-DDC Unofficial Driver Diagnostic Report (nuddc-ctl v%s) ===\n", kCtlVersionStr);

    /* 0. Live kernel version, IOCTL parity, TESTSIGNING, COM & stale-DLL audit */
    {
        const KernelIoctlProbeResult ioctlProbe = ClassifyKernelIoctlProbes(
            leaseProbeOk, leaseProbeWinErr, leaseProbeErr,
            hasAsioInfo, asioInfoWinErr, asioInfoErr);
        if (ioctlProbe.ok) {
            ok(ioctlProbe.message.c_str());
        } else {
            warn(ioctlProbe.message.c_str());
        }

        std::wstring startOpts;
        if (ReadRegSzLocal(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control",
                           L"SystemStartOptions", 0, startOpts) &&
            ContainsAsciiCaseInsensitive(startOpts.c_str(), L"TESTSIGNING")) {
            ok("Windows TESTSIGNING boot option: ACTIVE.");
        } else {
            warn("Windows TESTSIGNING boot option not detected in SystemStartOptions.");
        }

        /* x64 and x86 ASIO COM InprocServer32 (single HKEY open per view) + leftover *.old.* check */
        const REGSAM comViews[2] = { KEY_WOW64_64KEY, KEY_WOW64_32KEY };
        const char*  comLabels[2] = { "x64", "x86" };
        bool comAllOk = true;
        std::string comSummary;
        for (int vi = 0; vi < 2; ++vi) {
            std::wstring dllPath;
            std::wstring threadModel;
            bool hasDll = false;
            bool hasTm  = false;
            HKEY hComKey = nullptr;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kAsioClsidRegKey, 0,
                              KEY_QUERY_VALUE | comViews[vi], &hComKey) == ERROR_SUCCESS) {
                hasDll = ReadRegSzFromKey(hComKey, nullptr, dllPath);
                hasTm  = ReadRegSzFromKey(hComKey, L"ThreadingModel", threadModel);
                RegCloseKey(hComKey);
            }
            const DWORD attrs = (hasDll && !dllPath.empty())
                ? GetFileAttributesW(dllPath.c_str())
                : INVALID_FILE_ATTRIBUTES;
            const bool exists = (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0U);
            const bool tmOk   = hasTm && ContainsAsciiCaseInsensitive(threadModel.c_str(), L"Both");
            if (!comSummary.empty()) { comSummary += " | "; }
            comSummary += comLabels[vi];
            comSummary += (exists && tmOk) ? "=OK" : (exists ? "=TM_MISMATCH" : "=MISSING");
            if (!exists || !tmOk) { comAllOk = false; }
        }
        std::snprintf(lineBuf, sizeof(lineBuf), "ASIO COM InprocServer32: %s.", comSummary.c_str());
        if (comAllOk) { ok(lineBuf); } else { warn(lineBuf); }

        std::wstring oldPattern = ResolveAsioInstallDir();
        oldPattern += L"\\nuddc_asio*.dll.old.*";
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW(oldPattern.c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            uint32_t oldCount = 0U;
            std::string firstOld = WideToUtf8(fd.cFileName);
            do { ++oldCount; } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
            std::snprintf(lineBuf, sizeof(lineBuf),
                          "Leftover locked ASIO DLL backup(s) detected (%u, e.g. %s): close & reopen audio players to load upgraded DLL!",
                          oldCount, firstOld.c_str());
            warn(lineBuf);
        } else {
            ok("Installed ASIO DLL directory clean (0 leftover *.old.* stale DLLs).");
        }

        /* Idle-safe PnP DriverVersion, parent USB xHCI host, hub siblings, IRQ affinity & selective suspend */
        std::wstring nuInstId;
        DEVINST nuDevInst = 0;
        if (FindPresentNuDdcInstance(deviceIndex, nuInstId, nuDevInst)) {
            wchar_t drvKeyBuf[256]{};
            ULONG drvKeyBytes = static_cast<ULONG>(sizeof(drvKeyBuf) - sizeof(wchar_t));
            if (CM_Get_DevNode_Registry_PropertyW(
                    nuDevInst, CM_DRP_DRIVER, nullptr, drvKeyBuf, &drvKeyBytes, 0) == CR_SUCCESS) {
                const size_t drvKeyChars = static_cast<size_t>(drvKeyBytes / sizeof(wchar_t));
                const size_t drvKeyMax   = (sizeof(drvKeyBuf) / sizeof(drvKeyBuf[0])) - 1U;
                drvKeyBuf[(drvKeyChars < drvKeyMax) ? drvKeyChars : drvKeyMax] = L'\0';
                drvKeyBuf[drvKeyMax] = L'\0';
            } else {
                drvKeyBuf[0] = L'\0';
            }
            if (drvKeyBuf[0] != L'\0') {
                std::wstring classKey = L"SYSTEM\\CurrentControlSet\\Control\\Class\\";
                classKey += drvKeyBuf;
                std::wstring drvVer;
                std::wstring infPath;
                HKEY hClassKey = nullptr;
                if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, classKey.c_str(), 0,
                                  KEY_QUERY_VALUE, &hClassKey) == ERROR_SUCCESS) {
                    (void)ReadRegSzFromKey(hClassKey, L"DriverVersion", drvVer);
                    (void)ReadRegSzFromKey(hClassKey, L"InfPath", infPath);
                    RegCloseKey(hClassKey);
                }
                const std::string drvVerUtf8 = WideToUtf8(drvVer);
                const std::string infPathUtf8 = WideToUtf8(infPath);
                std::snprintf(lineBuf, sizeof(lineBuf),
                              "Live PnP Driver: v%s (%s).",
                              drvVerUtf8.empty() ? "unknown" : drvVerUtf8.c_str(),
                              infPathUtf8.empty() ? "unknown" : infPathUtf8.c_str());
                if (drvVerUtf8 == kCtlVersionStr) {
                    ok(lineBuf);
                } else {
                    warn(lineBuf);
                }
            }

            /* Check NU-DDC Device Parameters selective suspend / D3 idle flags == 0 (single HKEY open) */
            std::wstring devParamKey = L"SYSTEM\\CurrentControlSet\\Enum\\";
            devParamKey += nuInstId;
            devParamKey += L"\\Device Parameters";
            DWORD epm = 0, ss = 0, d3Idle = 0;
            bool hasEpm = false, hasSs = false, hasD3Idle = false;
            HKEY hDevParamKey = nullptr;
            if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, devParamKey.c_str(), 0,
                              KEY_QUERY_VALUE, &hDevParamKey) == ERROR_SUCCESS) {
                hasEpm    = ReadRegDwordFromKey(hDevParamKey, L"EnhancedPowerManagementEnabled", epm);
                hasSs     = ReadRegDwordFromKey(hDevParamKey, L"SelectiveSuspendEnabled", ss);
                hasD3Idle = ReadRegDwordFromKey(hDevParamKey, L"AllowIdleIrpInD3", d3Idle);
                RegCloseKey(hDevParamKey);
            }
            if ((hasEpm && epm != 0U) || (hasSs && ss != 0U) || (hasD3Idle && d3Idle != 0U)) {
                std::snprintf(lineBuf, sizeof(lineBuf),
                              "USB power-saving flags enabled on NU-DDC (EPM=%lu, SS=%lu, D3Idle=%lu).",
                              static_cast<unsigned long>(epm),
                              static_cast<unsigned long>(ss),
                              static_cast<unsigned long>(d3Idle));
                warn(lineBuf);
            } else {
                ok("NU-DDC USB selective-suspend / D3-idle flags: DISABLED (0).");
            }

            /* Walk parent hub (sibling count) up to PCI xHCI controller + IRQ Affinity Policy */
            DEVINST curInst = nuDevInst;
            DEVINST hubInst = 0;
            uint32_t siblingCount = 0U;
            if (CM_Get_Parent(&hubInst, curInst, 0) == CR_SUCCESS && hubInst != 0) {
                DEVINST childInst = 0;
                if (CM_Get_Child(&childInst, hubInst, 0) == CR_SUCCESS) {
                    while (childInst != 0) {
                        if (childInst != nuDevInst) {
                            ++siblingCount;
                        }
                        DEVINST nextSib = 0;
                        if (CM_Get_Sibling(&nextSib, childInst, 0) != CR_SUCCESS) {
                            break;
                        }
                        childInst = nextSib;
                    }
                }
            }

            std::wstring pciId;
            DEVINST walk = hubInst;
            for (int hop = 0; hop < 8 && walk != 0; ++hop) {
                wchar_t idBuf[256]{};
                if (CM_Get_Device_IDW(walk, idBuf, static_cast<ULONG>(sizeof(idBuf) / sizeof(idBuf[0])), 0) == CR_SUCCESS) {
                    std::wstring wid(idBuf);
                    if (wid.size() >= 4U &&
                        (wid[0] == L'P' || wid[0] == L'p') &&
                        (wid[1] == L'C' || wid[1] == L'c') &&
                        (wid[2] == L'I' || wid[2] == L'i') &&
                        wid[3] == L'\\') {
                        pciId = wid;
                        break;
                    }
                }
                DEVINST nextParent = 0;
                if (CM_Get_Parent(&nextParent, walk, 0) != CR_SUCCESS) {
                    break;
                }
                walk = nextParent;
            }

            if (!pciId.empty()) {
                std::wstring affKey = L"SYSTEM\\CurrentControlSet\\Enum\\";
                affKey += pciId;
                affKey += L"\\Device Parameters\\Interrupt Management\\Affinity Policy";
                DWORD devPolicy = 0U;
                bool hasDevPolicy = false;
                uint64_t affMask = 0ULL;
                bool hasAffMask = false;
                HKEY hAffKey = nullptr;
                if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, affKey.c_str(), 0,
                                  KEY_QUERY_VALUE, &hAffKey) == ERROR_SUCCESS) {
                    hasDevPolicy = ReadRegDwordFromKey(hAffKey, L"DevicePolicy", devPolicy);
                    hasAffMask   = QueryRegBinaryU64Open(hAffKey, L"AssignmentSetOverride", affMask);
                    RegCloseKey(hAffKey);
                }
                char affDesc[64]{};
                if (hasDevPolicy && devPolicy == 4U && hasAffMask) {
                    std::snprintf(affDesc, sizeof(affDesc), "Pinned (Policy=4, Mask=0x%llX)",
                                  static_cast<unsigned long long>(affMask));
                } else {
                    std::snprintf(affDesc, sizeof(affDesc), "Default (OS scheduler)");
                }
                std::snprintf(lineBuf, sizeof(lineBuf),
                              "USB Host (idle-safe): %s | Hub siblings=%u | IRQ Affinity=%s.",
                              WideToUtf8(pciId).c_str(),
                              siblingCount,
                              affDesc);
                ok(lineBuf);
            }
        }
    }

    /* 1. Hardware, edition & descriptor topology checks */
    {
        const bool hybridEnabled = (caps.FeaturesFlags & NUDDC_FEAT_WASAPI_CHILD_ENABLED) != 0U;
        const bool ksConnected   = (caps.FeaturesFlags & NUDDC_FEAT_WASAPI_KS_CONNECTED) != 0U;
        if (hybridEnabled) {
            if (ksConnected) {
                ok("Edition: Hybrid (ASIO + WASAPI | KS Child: CONNECTED).");
            } else {
                warn("Edition: Hybrid (ASIO + WASAPI | KS Child: NOT ATTACHED). "
                     "Check nuddc_ks.sys / nuddc_ks.inf binding for NUDDC_ENUM\\VID_20B1&PID_3066&KS.");
            }
        } else {
            ok("Edition: ASIO-Only (WASAPI child PDO disabled).");
        }
    }

    if (caps.VendorId == 0x20B1U && caps.ProductId == 0x3066U) {
        ok("USB ID matches WATERFALL NU-DDC (VID_20B1&PID_3066).");
    } else {
        std::snprintf(lineBuf, sizeof(lineBuf),
                      "Unexpected USB ID: VID=0x%x PID=0x%x",
                      static_cast<unsigned>(caps.VendorId),
                      static_cast<unsigned>(caps.ProductId));
        warn(lineBuf);
    }

    if (caps.AcInterfaceNumber == 0 && caps.ClockSelectorId == 40 &&
        caps.ClockSourceId == 41 && caps.FeatureUnitId == 10 &&
        caps.DfuInterfaceNumber == 2) {
        ok("UAC2 topology verified (AC=0, Sel=40, Clk=41, FU=10, DFU=2 isolated).");
    } else {
        std::snprintf(lineBuf, sizeof(lineBuf),
                      "Topology differs from NU-DDC profile (AC=%u, Sel=%u, Clk=%u, FU=%u, DFU=%u).",
                      static_cast<unsigned>(caps.AcInterfaceNumber),
                      static_cast<unsigned>(caps.ClockSelectorId),
                      static_cast<unsigned>(caps.ClockSourceId),
                      static_cast<unsigned>(caps.FeatureUnitId),
                      static_cast<unsigned>(caps.DfuInterfaceNumber));
        warn(lineBuf);
    }

    const bool fuVerified =
        ((caps.FuInitNormalized & NUDDC_FU_NORM_VERIFIED_OK) != 0U) ||
        ((caps.FuInitNormalized & (NUDDC_FU_NORM_UNMUTED | NUDDC_FU_NORM_VOL_RESET_0DB)) ==
         (NUDDC_FU_NORM_UNMUTED | NUDDC_FU_NORM_VOL_RESET_0DB));
    if (fuVerified) {
        std::snprintf(lineBuf, sizeof(lineBuf),
                      "Feature Unit 10 bit-perfect guard active (flags=0x%x).",
                      static_cast<unsigned>(caps.FuInitNormalized));
        ok(lineBuf);
    } else {
        std::snprintf(lineBuf, sizeof(lineBuf),
                      "Feature Unit 10 normalization not verified (FuInitNormalized=0x%x).",
                      static_cast<unsigned>(caps.FuInitNormalized));
        warn(lineBuf);
    }

    /* 2. Stream & USB error checks */
    if (stats.StreamState == NUDDC_STATE_ERROR) {
        std::snprintf(lineBuf, sizeof(lineBuf),
                      "Stream is in ERROR state (Owner: %s).",
                      StreamOwnerToString(stats.StreamOwner));
        fail(lineBuf);
    } else {
        std::snprintf(lineBuf, sizeof(lineBuf),
                      "Stream state: %s (Owner: %s, %u Hz, %s).",
                      StreamStateToString(stats.StreamState),
                      StreamOwnerToString(stats.StreamOwner),
                      stats.SampleRateHz,
                      FormatTagToString(stats.FormatTag));
        ok(lineBuf);
    }

    const bool streamRunning = (stats.StreamState == NUDDC_STATE_RUNNING);
    const bool benignStopCancelUsbd =
        (!streamRunning && stats.LastUsbdStatus == 0xC0010000U); /* USBD_STATUS_CANCELED */
    const bool benignStopDropped =
        (!streamRunning &&
         stats.RingUnderrunCount == 0U &&
         stats.BadStartFrameCount == 0U &&
         (stats.LastUsbdStatus == 0U || benignStopCancelUsbd));
    const bool hasRealUsbdErr =
        (stats.LastUsbdStatus != 0U && !benignStopCancelUsbd);
    const bool hasRealDropErr =
        (stats.DroppedPacketCount > 0U && !benignStopDropped);

    if (stats.RingUnderrunCount == 0U && !hasRealDropErr &&
        stats.BadStartFrameCount == 0U && !hasRealUsbdErr) {
        if (stats.DroppedPacketCount == 0U && stats.LastUsbdStatus == 0U) {
            ok("Zero XRUN / dropped packets / BadStartFrame / USBD errors.");
        } else {
            std::snprintf(lineBuf, sizeof(lineBuf),
                          "Zero active XRUN (stopped-stream cancel artifact ignored: Dropped=%u, LastUsbdStatus=0x%08X).",
                          stats.DroppedPacketCount,
                          stats.LastUsbdStatus);
            ok(lineBuf);
        }
    } else {
        std::snprintf(lineBuf, sizeof(lineBuf),
                      "Stream errors detected: Underrun=%u, Dropped=%u, BadStartFrame=%u, LastUsbdStatus=0x%X",
                      stats.RingUnderrunCount,
                      stats.DroppedPacketCount,
                      stats.BadStartFrameCount,
                      stats.LastUsbdStatus);
        warn(lineBuf);
    }

    /* 3. Zero-Copy, Contiguous DMA, <4GB DMA, 64KB WaveRT & Chained MDL checks */
    const NUDDC_TUNING_PARAMS& t = stats.CurrentTuning;
    {
        const uint64_t totalUrbs = stats.ZeroCopyUrbCount + stats.CopyFallbackUrbCount;
        const std::string contigStr = ContiguousDmaFlagsToString(stats.ContiguousDmaFlags);
        char pctPart[32]{};
        if (totalUrbs > 0ULL) {
            const double pct = (100.0 * static_cast<double>(stats.ZeroCopyUrbCount)) /
                               static_cast<double>(totalUrbs);
            std::snprintf(pctPart, sizeof(pctPart), ", %.2f%% ZC", pct);
        }
        /*
         * ASIO SHM uses a BSOD-safe kernel Section object (pageable-quota VAD pinned for
         * Zero-Copy DMA) rather than MmAllocateContiguousNodeMemory, so ASIO requires
         * OutDmaBufContig and Out<4GB|Fb<4GB while still printing ShmContig/Shm<4GB when
         * granted by the OS. WASAPI retains full WaveRT contiguous and <4GB checks.
         */
        const uint32_t expectedContig =
            (stats.StreamOwner == NUDDC_OWNER_WASAPI)
                ? (NUDDC_DMA_FLAG_WASAPI_CONTIGUOUS | NUDDC_DMA_FLAG_OUT_CONTIGUOUS)
                : NUDDC_DMA_FLAG_OUT_CONTIGUOUS;
        const bool nonContigWarn =
            (stats.StreamState == NUDDC_STATE_RUNNING &&
             (stats.ContiguousDmaFlags & expectedContig) != expectedContig);

        std::snprintf(lineBuf, sizeof(lineBuf),
                      "DMA Zero-Copy=%u (zc_urbs=%llu, copy_fallback=%llu%s), ContiguousDma=0x%X (%s).%s",
                      t.ZeroCopyMode,
                      static_cast<unsigned long long>(stats.ZeroCopyUrbCount),
                      static_cast<unsigned long long>(stats.CopyFallbackUrbCount),
                      pctPart,
                      stats.ContiguousDmaFlags,
                      contigStr.c_str(),
                      nonContigWarn ? " (Non-contiguous fallback occurred.)" : "");
        if (nonContigWarn) {
            warn(lineBuf);
        } else {
            ok(lineBuf);
        }

        /* xHCI <4 GB physical DMA check (informational OK for both <4GB and 64-bit SG fallback) */
        const uint32_t expectedBelow4Gb =
            (stats.StreamOwner == NUDDC_OWNER_WASAPI)
                ? (NUDDC_DMA_FLAG_WASAPI_BELOW_4GB | NUDDC_DMA_FLAG_OUT_BELOW_4GB | NUDDC_DMA_FLAG_FB_BELOW_4GB)
                : (NUDDC_DMA_FLAG_OUT_BELOW_4GB | NUDDC_DMA_FLAG_FB_BELOW_4GB);
        if (stats.StreamState == NUDDC_STATE_RUNNING) {
            const uint32_t presentBelow4Gb = stats.ContiguousDmaFlags & expectedBelow4Gb;
            if (presentBelow4Gb == expectedBelow4Gb) {
                const bool asioZcShm64 =
                    (stats.StreamOwner == NUDDC_OWNER_ASIO) &&
                    ((stats.ContiguousDmaFlags & NUDDC_DMA_FLAG_SHM_BELOW_4GB) == 0U) &&
                    (t.ZeroCopyMode != 0U || stats.ZeroCopyUrbCount > 0ULL);
                if (asioZcShm64) {
                    std::snprintf(lineBuf, sizeof(lineBuf),
                                  "xHCI DMA: Pools <4GB (%s); ASIO Zero-Copy SHM uses native 64-bit SG DMA (ZwCreateSection).",
                                  ContiguousDmaFlagsToString(presentBelow4Gb).c_str());
                } else {
                    const uint32_t displayBelow4Gb =
                        (stats.StreamOwner == NUDDC_OWNER_WASAPI)
                            ? presentBelow4Gb
                            : (presentBelow4Gb | (stats.ContiguousDmaFlags & NUDDC_DMA_FLAG_SHM_BELOW_4GB));
                    std::snprintf(lineBuf, sizeof(lineBuf),
                                  "xHCI <4GB physical DMA: ACTIVE (%s).",
                                  ContiguousDmaFlagsToString(displayBelow4Gb).c_str());
                }
                ok(lineBuf);
            } else {
                std::snprintf(lineBuf, sizeof(lineBuf),
                              "xHCI DMA: Using 64-bit physical DMA (>4GB fallback; present=0x%X, preferred=0x%X).",
                              presentBelow4Gb, expectedBelow4Gb);
                ok(lineBuf);
            }
        } else {
            const uint32_t anyBelow4Gb =
                stats.ContiguousDmaFlags &
                (NUDDC_DMA_FLAG_SHM_BELOW_4GB | NUDDC_DMA_FLAG_OUT_BELOW_4GB |
                 NUDDC_DMA_FLAG_WASAPI_BELOW_4GB | NUDDC_DMA_FLAG_FB_BELOW_4GB);
            if (anyBelow4Gb != 0U) {
                std::snprintf(lineBuf, sizeof(lineBuf),
                              "xHCI <4GB physical DMA: READY (%s).",
                              ContiguousDmaFlagsToString(anyBelow4Gb).c_str());
                ok(lineBuf);
            } else {
                ok("xHCI <4GB physical DMA: idle (pools not yet allocated).");
            }
        }

        /* WaveRT 64KB boundary split-free status */
        if ((stats.ContiguousDmaFlags & NUDDC_DMA_FLAG_WASAPI_NO_64K_SPLIT) != 0U) {
            ok("WaveRT 64KB boundary guard: ACTIVE (WasapiNo64kSplit; 0% xHCI TRB split).");
        } else if (stats.StreamOwner == NUDDC_OWNER_WASAPI && stats.StreamState == NUDDC_STATE_RUNNING) {
            ok("WaveRT 64KB boundary guard: inactive (WaveRT buffer > 64KB or boundary fallback).");
        }

        /* Chained Partial-MDL wrap status */
        const bool capChained = (caps.FeaturesFlags & NUDDC_FEAT_CHAINED_MDLS_SUPPORTED) != 0U;
        const bool reqChained = (t.ExtFlags & NUDDC_EXT_REQ_CHAINED_MDL) != 0U;
        const bool actChained = (t.ExtFlags & NUDDC_EXT_STAT_CHAINED_MDL_ACTIVE) != 0U;
        const bool fbChained  = (t.ExtFlags & NUDDC_EXT_STAT_CHAINED_MDL_FALLBACK) != 0U;
        if (fbChained) {
            warn("Chained MDL (100% Zero-Copy wrap): FALLBACK latched (using DmaBuf copy on wrap).");
        } else if (actChained) {
            ok("Chained MDL (100% Zero-Copy wrap): ACTIVE (xHCI ChainedMdls supported; 0% wrap copy).");
        } else if (reqChained) {
            std::snprintf(lineBuf, sizeof(lineBuf),
                          "Chained MDL (100%% Zero-Copy wrap): ENABLED (standby; xHCI capability=%s).",
                          capChained ? "SUPPORTED" : "NOT SUPPORTED");
            ok(lineBuf);
        } else {
            ok("Chained MDL (100% Zero-Copy wrap): OFF (disabled by tuning).");
        }
    }

    /* 4. Feedback loop, Sparse 1-pkt FB, PPM Cache & Rate-Change Pre-Roll checks */
    if (stats.StreamState == NUDDC_STATE_RUNNING && stats.FeedbackValidCount == 0ULL) {
        warn("Stream is RUNNING but FeedbackValidCount is 0 (EP 0x81 not reporting yet).");
    } else if (stats.FeedbackValidCount > 0ULL) {
        const double smooth = Fixed32_32ToDouble(stats.FbSmoothed32_32);
        const bool hasRate = (stats.SampleRateHz != 0U);
        const double ppm = hasRate ? PpmFromNominal(smooth, stats.SampleRateHz) : 0.0;
        const std::string ppmTag = FormatPpmTag(smooth, stats.SampleRateHz);
        std::snprintf(lineBuf, sizeof(lineBuf),
                      "Feedback filter=%s, fb_urb=%ums, fb_align=%u, valid=%llu, "
                      "smoothed=%.5f %s, invalid=%u, outlier=%u, spike_rej=%u.",
                      FbFilterModeToString(t.FeedbackFilterMode),
                      t.EffectiveFbUrbMs,
                      t.FbPhaseAlign,
                      static_cast<unsigned long long>(stats.FeedbackValidCount),
                      smooth,
                      ppmTag.c_str(),
                      stats.FeedbackInvalidCount,
                      stats.FeedbackOutlierCount,
                      stats.FeedbackSpikeRejectedCount);
        const uint64_t fbSpikeDenom =
            stats.FeedbackValidCount + static_cast<uint64_t>(stats.FeedbackSpikeRejectedCount);
        const bool excessiveSpikes =
            (stats.FeedbackSpikeRejectedCount > 10U) &&
            (fbSpikeDenom > 0ULL) &&
            (static_cast<uint64_t>(stats.FeedbackSpikeRejectedCount) * 20ULL > fbSpikeDenom);
        const double absPpm = (ppm < 0.0) ? -ppm : ppm;
        if ((hasRate && absPpm > 500.0) || stats.FeedbackInvalidCount > 0U ||
            stats.FeedbackOutlierCount > 0U || excessiveSpikes) {
            warn(lineBuf);
        } else {
            ok(lineBuf);
        }
    } else {
        std::snprintf(lineBuf, sizeof(lineBuf),
                      "Feedback configured: filter=%s, fb_urb=%ums, fb_align=%u (no samples yet).",
                      FbFilterModeToString(t.FeedbackFilterMode),
                      t.EffectiveFbUrbMs,
                      t.FbPhaseAlign);
        ok(lineBuf);
    }

    {
        const bool reqSparse = (t.ExtFlags & NUDDC_EXT_REQ_FB_SPARSE_1PKT) != 0U;
        const bool actSparse = (t.ExtFlags & NUDDC_EXT_STAT_FB_SPARSE_ACTIVE) != 0U;
        const bool fbSparse  = (t.ExtFlags & NUDDC_EXT_STAT_FB_SPARSE_FALLBACK) != 0U;
        if (fbSparse) {
            warn("Sparse 1-pkt FB (62.5 Hz): FALLBACK latched (auto-switched to deduplicated contiguous FB).");
        } else if (actSparse) {
            ok("Sparse 1-pkt FB (62.5 Hz): ACTIVE (OUT-end MSI coalesced).");
        } else if (reqSparse) {
            ok("Sparse 1-pkt FB (62.5 Hz): ENABLED (standby until RUNNING with Explicit Start + FbAlign=1).");
        } else {
            ok("Sparse 1-pkt FB (62.5 Hz): OFF (deduplicated contiguous mode).");
        }

        const char* ppmState = ((t.ExtFlags & NUDDC_EXT_REQ_PPM_CACHE) == 0U)
                                   ? "OFF"
                                   : (((t.ExtFlags & NUDDC_EXT_STAT_PPM_CACHE_HIT) != 0U) ? "HIT" : "ON");
        const bool crystalLocked = (t.ExtFlags & NUDDC_EXT_STAT_CRYSTAL_LOCKED) != 0U;
        const bool type2Active   = (t.ExtFlags & NUDDC_EXT_STAT_TYPE2_ACTIVE) != 0U;
        const char* crystalState = (!streamRunning)
                                       ? "standby"
                                       : (crystalLocked ? "LOCKED" : "tracking");
        std::snprintf(lineBuf, sizeof(lineBuf),
                      "ExtFlags=0x%04X (%s) | PpmCache=%s | CrystalLock=%s | Type2=%s | RateChangePreroll=%u ms.",
                      static_cast<unsigned>(t.ExtFlags),
                      ExtFlagsToString(t.ExtFlags).c_str(),
                      ppmState,
                      crystalState,
                      type2Active ? "ACTIVE" : "standby",
                      static_cast<unsigned>(t.RateChangePrerollMs));
        ok(lineBuf);
    }

    /* 5. DPC, Telemetry, ASIO SIMD, Batch & Live ASIO Runtime (IOCTL 0x808) checks */
    bool diagBufExists = false;
    uint32_t diagPrefFrames = 0U;
    std::string diagRegErr;
    const bool diagBufReadOk = ReadPreferredBufferFrames(diagBufExists, diagPrefFrames, diagRegErr);
    {
        const std::string diagBatchStr = FormatBatchSummaryForDisplay(
            t, stats.SampleRateHz, hasAsioInfo ? &asioInfo : nullptr,
            &diagBufExists, diagPrefFrames);
        std::snprintf(lineBuf, sizeof(lineBuf),
                      "Telemetry=%s, ASIO SIMD=%s, ASIO Batch=%s.",
                      TelemetryModeToString(t.TelemetryMode),
                      SimdModeToString(t.AsioSimdMode),
                      diagBatchStr.c_str());
        ok(lineBuf);

        if (hasAsioInfo) {
            const uint32_t targetAsioCpu = asioInfo.RequestedAsioCpu;
            char targetStr[32]{};
            if (targetAsioCpu == NUDDC_CPU_UNCHANGED) {
                std::snprintf(targetStr, sizeof(targetStr), "auto");
            } else {
                std::snprintf(targetStr, sizeof(targetStr), "#%u", targetAsioCpu);
            }
            if ((asioInfo.Flags & NUDDC_ASIO_INFO_FLAG_SHM_MAPPED) != 0U) {
                const bool activeOwner = (asioInfo.Flags & NUDDC_ASIO_INFO_FLAG_ACTIVE_OWNER) != 0U;
                char workerCpuStr[32]{};
                if (asioInfo.ActiveAsioCpuIndex == NUDDC_CPU_UNCHANGED) {
                    std::snprintf(workerCpuStr, sizeof(workerCpuStr), "pending");
                } else {
                    std::snprintf(workerCpuStr, sizeof(workerCpuStr), "CPU #%u", asioInfo.ActiveAsioCpuIndex);
                }
                const bool cpuMismatch =
                    streamRunning && activeOwner &&
                    (targetAsioCpu != NUDDC_CPU_UNCHANGED) &&
                    (asioInfo.ActiveAsioCpuIndex != NUDDC_CPU_UNCHANGED) &&
                    (asioInfo.ActiveAsioCpuIndex != targetAsioCpu);
                const bool noMmcssActive = (asioInfo.Flags & NUDDC_ASIO_INFO_FLAG_NO_MMCSS_ACTIVE) != 0U;
                std::snprintf(lineBuf, sizeof(lineBuf),
                              "ASIO Runtime (IOCTL 0x808): %s | Worker=%s (target %s) | Sched=%s | Buf=%u fr | RingCap=%u fr | LowWater=%u fr.",
                              activeOwner ? "ACTIVE_OWNER" : "SHM_MAPPED",
                              workerCpuStr,
                              targetStr,
                              noMmcssActive ? "NO-MMCSS" : "MMCSS",
                              asioInfo.AsioBufferFrames,
                              asioInfo.RingCapacityFrames,
                              asioInfo.NotifyThresholdFrames);
                if (cpuMismatch) { warn(lineBuf); } else { ok(lineBuf); }
            } else {
                std::snprintf(lineBuf, sizeof(lineBuf),
                              "ASIO Runtime (IOCTL 0x808): idle (SHM unmapped; target %s).",
                              targetStr);
                ok(lineBuf);
            }
        }
    }

    const bool diagLeaseActive = (t.ExtFlags & NUDDC_EXT_STAT_TELEM_LEASE_ACTIVE) != 0U;
    const bool diagEffFull = (t.TelemetryMode == NUDDC_TELEM_FULL) || diagLeaseActive;

    const TelemetryModeDiagResult telemDiag = ClassifyTelemetryModeDiag(t);
    if (telemDiag.isWarn) {
        warn(telemDiag.message.c_str());
    } else if (telemDiag.isInfo) {
        info(telemDiag.message.c_str());
    }

    if (!diagEffFull) {
        if (stats.DpcCount > 0ULL) {
            std::snprintf(lineBuf, sizeof(lineBuf),
                          "Silent telemetry active (DpcCount=%llu, 1st-DPC core=CPU #%u; QPC timing skipped).",
                          static_cast<unsigned long long>(stats.DpcCount),
                          stats.LastDpcCpuCore);
            ok(lineBuf);
        } else {
            ok("Silent telemetry active (DpcCount=0, stream idle; 1st-DPC core captures on playback).");
        }
    } else if (stats.DpcCount > 0ULL) {
        const bool hasFullTelemSamples =
            (stats.DpcLastUs > 0U || stats.DpcMaxUs > 0U || stats.DpcAvgUs_x100 > 0U);
        if (!hasFullTelemSamples) {
            std::snprintf(lineBuf, sizeof(lineBuf),
                          "Full telemetry enabled (DpcCount=%llu from prior silent playback; awaiting live full-telemetry DPC samples).",
                          static_cast<unsigned long long>(stats.DpcCount));
            ok(lineBuf);
        } else {
            const bool dpcWarn = (stats.DpcMaxUs >= 500U);
            std::snprintf(lineBuf, sizeof(lineBuf),
                          "DPC count=%llu, last=%u us, avg=%.2f us, max=%u us, core=CPU #%u, migrations=%u.%s",
                          static_cast<unsigned long long>(stats.DpcCount),
                          stats.DpcLastUs,
                          static_cast<double>(stats.DpcAvgUs_x100) / 100.0,
                          stats.DpcMaxUs,
                          stats.LastDpcCpuCore,
                          stats.CoreMigrationCount,
                          dpcWarn ? " (High peak DPC latency >= 500 us)." : "");
            if (dpcWarn) {
                warn(lineBuf);
            } else {
                ok(lineBuf);
            }
        }
    } else {
        ok("No DPC executions recorded yet (stream idle).");
    }

    /* 6. Tuning clamps & debug EP0 check */
    {
        const TuningClampsDiagResult clampDiag = ClassifyTuningClampsDiag(
            stats.StreamOwner, stats.StreamState, stats.SampleRateHz, t);
        if (clampDiag.isWarn) {
            warn(clampDiag.message.c_str());
        } else if (clampDiag.isInfo) {
            info(clampDiag.message.c_str());
        } else {
            ok(clampDiag.message.c_str());
        }
    }

    if (t.DebugEp0PollMs > 0U || stats.Ep0DebugPollsSent > 0U) {
        std::snprintf(lineBuf, sizeof(lineBuf),
                      "Debug EP0 polling activity detected (interval=%u ms, sent=%u). "
                      "EP0 polling must remain 0 (silent) for clean playback.",
                      t.DebugEp0PollMs, stats.Ep0DebugPollsSent);
        warn(lineBuf);
    } else {
        ok("Streaming EP0 silence verified (DebugEp0PollMs=0, polls=0).");
    }

    /* 7. HKCU Preferred ASIO Buffer & NO-MMCSS opt-in check */
    {
        if (!diagBufReadOk) {
            std::snprintf(lineBuf, sizeof(lineBuf),
                          "HKCU PreferredBufferFrames read failed: %s", diagRegErr.c_str());
            warn(lineBuf);
        } else {
            const std::string fmt = FormatBufferSetting(diagBufExists, diagPrefFrames);
            std::snprintf(lineBuf, sizeof(lineBuf),
                          "HKCU PreferredBufferFrames=%s", fmt.c_str());
            if (diagBufExists && !IsValidPreferredBufferFrames(diagPrefFrames)) {
                warn(lineBuf);
            } else {
                ok(lineBuf);
            }
        }

        bool nmExists = false;
        uint32_t nmVal = 0U;
        std::string nmErr;
        if (!ReadHkcuDwordValue(kRegNoMmcssValue, nmExists, nmVal, nmErr)) {
            std::snprintf(lineBuf, sizeof(lineBuf),
                          "HKCU NoMmcssDedicatedCore read failed: %s", nmErr.c_str());
            warn(lineBuf);
        } else {
            const bool optInOn  = nmExists && (nmVal == 1U);
            const bool optInBad = nmExists && (nmVal > 1U);
            const char* liveSched =
                (hasAsioInfo && (asioInfo.Flags & NUDDC_ASIO_INFO_FLAG_SHM_MAPPED) != 0U)
                    ? (((asioInfo.Flags & NUDDC_ASIO_INFO_FLAG_NO_MMCSS_ACTIVE) != 0U)
                           ? "NO-MMCSS"
                           : "MMCSS")
                    : "idle";
            std::snprintf(lineBuf, sizeof(lineBuf),
                          "HKCU NoMmcssDedicatedCore=%u (%s) | Live ASIO Scheduler=%s.",
                          nmExists ? nmVal : 0U,
                          optInOn ? "opt-in ON"
                                  : (optInBad ? "OFF - invalid DWORD; requires 1" : "OFF - default safe MMCSS"),
                          liveSched);
            if (optInBad) { warn(lineBuf); } else { ok(lineBuf); }
        }
    }

    std::printf("\nOverall: ");
    if (emit.errCount > 0U) {
        std::printf("ERRORS (%u error, %u warning)\n", emit.errCount, emit.warnCount);
        return 2;
    }
    if (emit.warnCount > 0U) {
        std::printf("WARNINGS (%u warning)\n", emit.warnCount);
        return 0;
    }
    std::printf("HEALTHY (0 errors, 0 warnings)\n");
    return 0;
}

int CmdDiag(uint32_t deviceIndex) {
    NuddcClient client;
    std::string err;
    if (!client.Open(deviceIndex, false, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    NUDDC_CAPS_OUT caps{};
    NUDDC_STATS_OUT stats{};
    if (!client.GetCaps(caps, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }
    if (!client.GetStats(false, stats, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    /* Zero-mutation probes for kernel IOCTLs (0x807 TelemetryLease & 0x808 GetAsioInfo) */
    std::string leaseProbeErr;
    const bool leaseProbeOk = client.SetTelemetryLease(false, leaseProbeErr);
    const DWORD leaseProbeWinErr = client.LastWin32Error();
    NUDDC_ASIO_INFO_OUT asioInfo{};
    std::string asioInfoErr;
    const bool hasAsioInfo = client.GetAsioInfo(asioInfo, asioInfoErr);
    const DWORD asioInfoWinErr = client.LastWin32Error();

    return PrintDiagReport(
        deviceIndex, caps, stats,
        leaseProbeOk, leaseProbeWinErr, leaseProbeErr,
        hasAsioInfo, asioInfo, asioInfoWinErr, asioInfoErr);
}

/* [C1] Single-process / single-handle combined caps + stats + diag snapshot (4 IOCTLs total).
 * Contract: returns exit code 0 whenever Open + GetCaps + GetStats succeed, even when diag
 * reports Overall: ERRORS (GUI parses Overall: ERRORS from the DIAG section). */
int CmdSnapshot(uint32_t deviceIndex) {
    NuddcClient client;
    std::string err;
    if (!client.Open(deviceIndex, false, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    NUDDC_CAPS_OUT caps{};
    if (!client.GetCaps(caps, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    NUDDC_STATS_OUT stats{};
    if (!client.GetStats(false, stats, err)) {
        std::fprintf(stderr, "[ERR] %s\n", err.c_str());
        return 1;
    }

    NUDDC_ASIO_INFO_OUT asioInfo{};
    std::string asioInfoErr;
    const bool hasAsioInfo = client.GetAsioInfo(asioInfo, asioInfoErr);
    const DWORD asioInfoWinErr = client.LastWin32Error();

    std::string leaseProbeErr;
    const bool leaseProbeOk = client.SetTelemetryLease(false, leaseProbeErr);
    const DWORD leaseProbeWinErr = client.LastWin32Error();

    std::printf("<<<NUDDC_SNAPSHOT_CAPS>>>\n");
    PrintCapsReport(client.DevicePath().c_str(), caps);
    std::printf("<<<NUDDC_SNAPSHOT_STATS>>>\n");
    PrintStatsSnapshot(stats, false, hasAsioInfo ? &asioInfo : nullptr);
    std::printf("<<<NUDDC_SNAPSHOT_DIAG>>>\n");
    (void)PrintDiagReport(
        deviceIndex, caps, stats,
        leaseProbeOk, leaseProbeWinErr, leaseProbeErr,
        hasAsioInfo, asioInfo, asioInfoWinErr, asioInfoErr);
    std::printf("<<<NUDDC_SNAPSHOT_END>>>\n");
    return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
    (void)SetConsoleOutputCP(CP_UTF8);

    struct ConsoleCtrlGuard {
        ConsoleCtrlGuard() noexcept { SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE); }
        ~ConsoleCtrlGuard() noexcept { SetConsoleCtrlHandler(ConsoleCtrlHandler, FALSE); }
        ConsoleCtrlGuard(const ConsoleCtrlGuard&) = delete;
        ConsoleCtrlGuard& operator=(const ConsoleCtrlGuard&) = delete;
    } consoleCtrlGuard;

    uint32_t deviceIndex = 0;
    int argIdx = 1;

    while (argIdx < argc) {
        const char* arg = argv[argIdx];
        if (Eq(arg, "--device")) {
            if (argIdx + 1 >= argc || !ParseUint32Strict(argv[argIdx + 1], deviceIndex)) {
                std::fprintf(stderr, "[ERR] --device requires a non-negative integer index.\n");
                return 1;
            }
            argIdx += 2;
        } else if (Eq(arg, "-h") || Eq(arg, "--help") || Eq(arg, "help")) {
            PrintUsage();
            return 0;
        } else if (Eq(arg, "-V") || Eq(arg, "--version") || Eq(arg, "version")) {
            std::printf("nuddc-ctl v%s (ABI v1.0 0x%08X)\n", kCtlVersionStr, NUDDC_ABI_VERSION);
            return 0;
        } else {
            break;
        }
    }

    if (argIdx >= argc) {
        PrintUsage();
        return 1;
    }

    const char* cmd = argv[argIdx++];
    const int subArgc = argc - argIdx;
    char** subArgv = argv + argIdx;

    if (Eq(cmd, "caps")) {
        if (subArgc > 0) {
            std::fprintf(stderr, "[ERR] Unexpected argument for 'caps': %s\n", subArgv[0]);
            return 1;
        }
        return CmdCaps(deviceIndex);
    }
    if (Eq(cmd, "stats")) {
        return CmdStats(deviceIndex, subArgc, subArgv);
    }
    if (Eq(cmd, "tune")) {
        return CmdTune(deviceIndex, subArgc, subArgv);
    }
    if (Eq(cmd, "preset")) {
        return CmdPreset(deviceIndex, subArgc, subArgv);
    }
    if (Eq(cmd, "buffer")) {
        return CmdBuffer(subArgc, subArgv);
    }
    if (Eq(cmd, "diag")) {
        if (subArgc > 0) {
            std::fprintf(stderr, "[ERR] Unexpected argument for 'diag': %s\n", subArgv[0]);
            return 1;
        }
        return CmdDiag(deviceIndex);
    }
    if (Eq(cmd, "snapshot")) {
        if (subArgc > 0) {
            std::fprintf(stderr, "[ERR] Unexpected argument for 'snapshot': %s\n", subArgv[0]);
            return 1;
        }
        return CmdSnapshot(deviceIndex);
    }

    std::fprintf(stderr, "[ERR] Unknown command '%s'. Run 'nuddc-ctl --help'.\n", cmd);
    return 1;
}
