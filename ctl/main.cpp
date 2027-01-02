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

constexpr char    kCtlVersionStr[]   = "1.2.8.0";
constexpr wchar_t kRegSubKey[]       = L"Software\\NuddcUnofficial";
constexpr wchar_t kRegPrefBufValue[] = L"PreferredBufferFrames";
constexpr wchar_t kRegNoMmcssValue[] = L"NoMmcssDedicatedCore";
constexpr wchar_t kAsioClsidRegKey[] = L"SOFTWARE\\Classes\\CLSID\\" NUDDC_ASIO_CLSID_STR L"\\InprocServer32";

inline bool Eq(const char* a, const char* b) noexcept {
    return std::strcmp(a, b) == 0;
}

void WriteOut(const StrBuf& sb) noexcept {
    if (!sb.Empty()) {
        (void)std::fwrite(sb.Data(), 1U, sb.Size(), stdout);
    }
}

void WriteOutStr(const char* s) noexcept {
    if (s != nullptr && s[0] != '\0') {
        (void)std::fwrite(s, 1U, std::strlen(s), stdout);
    }
}

void FlushOut(StrBuf& sb) noexcept {
    WriteOut(sb);
    sb.Reset();
}

void WriteErrLine(const char* prefix, const char* msg) noexcept {
    if (prefix != nullptr && prefix[0] != '\0') {
        (void)std::fwrite(prefix, 1U, std::strlen(prefix), stderr);
    }
    if (msg != nullptr && msg[0] != '\0') {
        (void)std::fwrite(msg, 1U, std::strlen(msg), stderr);
    }
    (void)std::fwrite("\n", 1U, 1U, stderr);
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
    StackBuf<160> hdr;
    hdr.PutStr("NU-DDC Unofficial Driver Control & Diagnostics CLI (nuddc-ctl v")
       .PutStr(kCtlVersionStr)
       .PutStr(")\n\n");
    WriteOut(hdr);

    WriteOutStr(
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
        "        --chained-mdl 0|1             Chained Partial-MDL wrap (100% Zero-Copy)\n"
        "        --ppm-cache 0|1               Per-rate converged crystal ppm seed cache\n"
        "        --preroll 0..");

    StackBuf<kUsageDynamicBlockBufCap> mid;
    FormatUsageDynamicBlockTo(mid);
    WriteOut(mid);

    WriteOutStr(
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
        "      Combined caps + stats + diag output in a single process / single device handle.\n");
}

__declspec(noinline) void PrintDriverClampNote(uint32_t clampedFlags) {
    if (clampedFlags == 0U) {
        return;
    }
    const uint32_t featureOnlyMask = NUDDC_CLAMP_PACING_MODE | NUDDC_CLAMP_ZERO_COPY;
    const char* reason = ((clampedFlags & NUDDC_CLAMP_WAVERT_BUFFER) != 0U)
        ? "WaveRT buffer period / safety limit"
        : (((clampedFlags & ~featureOnlyMask) == 0U)
            ? "feature compatibility auto-adjustment"
            : "XMOS FIFO / format safety limit");
    StackBuf<256> sb;
    sb.PutStr("[NOTE] Driver clamped parameter(s): ");
    FormatClampedFlagsTo(sb, clampedFlags);
    sb.PutStr(" (").PutStr(reason).PutStr(").\n");
    WriteOut(sb);
}

void FormatBatchSummaryTo(StrBuf& out,
                          const NUDDC_TUNING_PARAMS& t,
                          uint32_t sampleRateHz = 0U,
                          const NUDDC_ASIO_INFO_OUT* liveAsio = nullptr,
                          const bool* preReadHasPrefBuf = nullptr,
                          uint32_t preReadPrefBufFrames = 0U) {
    /* [C5] Skip HKCU registry read (and delay-loaded advapi32.dll) when Batch == 1x or idle (rate == 0). */
    const uint32_t reqMult = NUDDC_ASIO_BATCH_CODE_TO_MULT(NUDDC_EXT_GET_BATCH_CODE(t.ExtFlags));
    if (reqMult <= 1U || sampleRateHz == 0U) {
        FormatAsioBatchSummaryTo(out, t, sampleRateHz, false, 0U);
        return;
    }
    if (liveAsio != nullptr &&
        (liveAsio->Flags & NUDDC_ASIO_INFO_FLAG_SHM_MAPPED) != 0U &&
        liveAsio->AsioBufferFrames > 0U &&
        liveAsio->RingCapacityFrames > 0U) {
        const uint32_t rateForBatch = (sampleRateHz > 0U) ? sampleRateHz : liveAsio->SampleRateHz;
        FormatAsioBatchSummaryLiveTo(
            out, t, rateForBatch, liveAsio->AsioBufferFrames, liveAsio->RingCapacityFrames);
        return;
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
    FormatAsioBatchSummaryTo(out, t, sampleRateHz, hasPrefBuf, prefBufFrames);
}

void PrintTuningSummary(const NUDDC_TUNING_PARAMS& t,
                        uint32_t sampleRateHz = 0U,
                        const NUDDC_ASIO_INFO_OUT* liveAsio = nullptr) {
    StackBuf<1024> sb;
    sb.PutStr("Tuning (Gen #").PutU32(t.TuningGeneration).PutStr("):\n")
      .PutStr("  URB Length     : req ").PutU32(t.UrbMs).PutStr(" ms -> eff ").PutU32(t.EffectiveUrbMs).PutStr(" ms\n")
      .PutStr("  URB Queue      : req ").PutU32(t.UrbQueueCount).PutStr(" -> eff ").PutU32(t.EffectiveQueueCount).PutChar('\n')
      .PutStr("  Zero-Copy DMA  : ").PutU32(t.ZeroCopyMode)
      .PutStr((t.ZeroCopyMode != 0U) ? " (Partial-MDL)\n" : " (Copy DmaBuf)\n")
      .PutStr("  FB URB Length  : req ");
    if (t.FbUrbMs == NUDDC_FB_URB_MS_AUTO) {
        sb.PutStr("auto");
    } else {
        sb.PutU32(t.FbUrbMs).PutStr(" ms");
    }
    sb.PutStr(" -> eff ").PutU32(t.EffectiveFbUrbMs).PutStr(" ms\n")
      .PutStr("  FB Phase Align : ").PutU32(t.FbPhaseAlign)
      .PutStr((t.FbPhaseAlign != 0U) ? " (Explicit aligned)\n" : " (ASAP)\n")
      .PutStr("  FB Filter Mode : ").PutStr(FbFilterModeToString(t.FeedbackFilterMode)).PutChar('\n')
      .PutStr("  Pacing Mode    : ").PutStr(PacingModeToString(t.PacingMode)).PutChar('\n')
      .PutStr("  FB Capture     : ").PutU32(t.FeedbackCaptureFrames).PutStr(" valid packets\n")
      .PutStr("  FB IIR Shift k : req ").PutU32(t.FeedbackIirShiftK).PutStr(" -> eff ").PutU32(t.EffectiveIirShiftK).PutChar('\n');
    FlushOut(sb);

    sb.PutStr("  Start Mode     : ").PutStr(StartModeToString(t.StartMode))
      .PutStr(" (margin ").PutU32(t.StartMarginFrames).PutStr(" ms)\n")
      .PutStr("  Debug EP0 Poll : ").PutU32(t.DebugEp0PollMs)
      .PutStr((t.DebugEp0PollMs == 0U) ? " ms (OFF - silent)\n" : " ms (ACTIVE)\n")
      .PutStr("  Target ASIO CPU: ");
    if (t.TargetAsioCpuIndex == NUDDC_CPU_UNCHANGED) {
        sb.PutStr("auto (OS scheduler)\n");
    } else {
        sb.PutStr("CPU #").PutU32(t.TargetAsioCpuIndex).PutChar('\n');
    }
    sb.PutStr("  ASIO SIMD Mode : ").PutStr(SimdModeToString(t.AsioSimdMode)).PutChar('\n')
      .PutStr("  ASIO Batch     : ");
    FormatBatchSummaryTo(sb, t, sampleRateHz, liveAsio);
    sb.PutChar('\n')
      .PutStr("  Telemetry Mode : ").PutStr(TelemetryModeToString(t.TelemetryMode)).PutChar('\n')
      .PutStr("  Rate Preroll   : ").PutU32(static_cast<uint32_t>(t.RateChangePrerollMs))
      .PutStr((t.RateChangePrerollMs == 0U) ? " ms (OFF)\n" : " ms (rate-change only)\n")
      .PutStr("  Ext Flags      : 0x").PutHex(static_cast<uint64_t>(t.ExtFlags), true, 4U).PutStr(" (");
    FormatExtFlagsTo(sb, t.ExtFlags);
    sb.PutStr(")\n  Clamped Flags  : ");
    FormatClampedFlagsTo(sb, t.ClampedFlags);
    sb.PutChar('\n');
    WriteOut(sb);
}

void PrintCapsReport(const char* devicePath, const NUDDC_CAPS_OUT& caps) {
    const uint32_t abiMajor = (caps.AbiVersion >> 16) & 0xFFFFU;
    const uint32_t abiMinor = caps.AbiVersion & 0xFFFFU;
    const bool hybridEnabled = (caps.FeaturesFlags & NUDDC_FEAT_WASAPI_CHILD_ENABLED) != 0U;
    const bool ksConnected   = (caps.FeaturesFlags & NUDDC_FEAT_WASAPI_KS_CONNECTED) != 0U;

    WriteOutStr("=== WATERFALL NU-DDC Device Capabilities ===\nPath        : ");
    WriteOutStr(devicePath);

    StackBuf<1024> sb;
    sb.PutStr("\nEdition     : ")
      .PutStr(hybridEnabled
                  ? (ksConnected
                         ? "Hybrid (ASIO + WASAPI | KS Child: CONNECTED)"
                         : "Hybrid (ASIO + WASAPI | KS Child: NOT ATTACHED)")
                  : "ASIO-Only")
      .PutStr("\nABI Version : v").PutU32(abiMajor).PutChar('.').PutU32(abiMinor)
      .PutStr(" (0x").PutHex(static_cast<uint64_t>(caps.AbiVersion), false, 8U).PutStr(")\n")
      .PutStr("USB ID      : VID=0x").PutHex(static_cast<uint64_t>(caps.VendorId), true, 4U)
      .PutStr(" PID=0x").PutHex(static_cast<uint64_t>(caps.ProductId), true, 4U)
      .PutStr(" bcdDevice=0x").PutHex(static_cast<uint64_t>(caps.BcdDevice), true, 4U)
      .PutStr("\n\nUAC2 Topology:\n"
              "  AC Interface    : IF ").PutU32(caps.AcInterfaceNumber)
      .PutStr("\n  Clock Selector  : ID ").PutU32(caps.ClockSelectorId)
      .PutStr(" (0x").PutHex(static_cast<uint64_t>(caps.ClockSelectorId), true).PutChar(')')
      .PutStr("\n  Clock Source    : ID ").PutU32(caps.ClockSourceId)
      .PutStr(" (0x").PutHex(static_cast<uint64_t>(caps.ClockSourceId), true).PutChar(')')
      .PutStr("\n  Feature Unit    : ID ").PutU32(caps.FeatureUnitId)
      .PutStr(" (0x").PutHex(static_cast<uint64_t>(caps.FeatureUnitId), true).PutChar(')')
      .PutStr("\n  DFU Interface   : IF ").PutU32(caps.DfuInterfaceNumber)
      .PutStr(" (Isolated / Untouched)\n\n");
    FlushOut(sb);
    sb.PutStr("Feature Unit Bit-Perfect Protection:\n"
              "  Raw Flags       : 0x").PutHex(static_cast<uint64_t>(caps.FuInitNormalized), false)
      .PutStr("\n  Verified OK     : ").PutStr(((caps.FuInitNormalized & NUDDC_FU_NORM_VERIFIED_OK) != 0U) ? "YES" : "NO")
      .PutStr("\n  Unmute Applied  : ").PutStr(((caps.FuInitNormalized & NUDDC_FU_NORM_UNMUTED) != 0U) ? "YES" : "NO")
      .PutStr("\n  0.00 dB Applied : ").PutStr(((caps.FuInitNormalized & NUDDC_FU_NORM_VOL_RESET_0DB) != 0U) ? "YES" : "NO")
      .PutStr("\n\nSupported Rates   : ");
    FormatSupportedRatesTo(sb, caps.SupportedRatesMask);
    sb.PutStr("\nChainedMdls       : ")
      .PutStr(((caps.FeaturesFlags & NUDDC_FEAT_CHAINED_MDLS_SUPPORTED) != 0U)
                  ? "SUPPORTED (100% Zero-Copy wrap)"
                  : "NOT SUPPORTED (DmaBuf copy on wrap)")
      .PutStr("\nFeature Flags     : 0x").PutHex(static_cast<uint64_t>(caps.FeaturesFlags), false);
    if ((caps.FeaturesFlags & NUDDC_FEAT_V1_PCM_384K_MAX) != 0U)        { sb.PutStr(" [V1_PCM_384K_MAX]"); }
    if ((caps.FeaturesFlags & NUDDC_FEAT_DSD_RAW_ALT_DETECTED) != 0U)   { sb.PutStr(" [DSD_RAW_ALT_DETECTED]"); }
    if ((caps.FeaturesFlags & NUDDC_FEAT_WASAPI_CHILD_ENABLED) != 0U)   { sb.PutStr(" [WASAPI_CHILD_ENABLED]"); }
    if ((caps.FeaturesFlags & NUDDC_FEAT_WASAPI_KS_CONNECTED) != 0U)    { sb.PutStr(" [WASAPI_KS_CONNECTED]"); }
    if ((caps.FeaturesFlags & NUDDC_FEAT_CHAINED_MDLS_SUPPORTED) != 0U) { sb.PutStr(" [CHAINED_MDLS_SUPPORTED]"); }
    sb.PutStr("\n\nAlternate Settings (").PutU32(caps.AltCapCount).PutStr("):\n");
    FlushOut(sb);

    const uint32_t count = (caps.AltCapCount <= NUDDC_MAX_ALT_CAPS) ? caps.AltCapCount : NUDDC_MAX_ALT_CAPS;
    for (uint32_t i = 0; i < count; ++i) {
        const NUDDC_ALT_CAP& a = caps.AltCaps[i];
        sb.PutStr("  [").PutU32(i).PutStr("] IF ").PutU32(a.InterfaceNumber)
          .PutStr(" Alt ").PutU32(a.AltSetting).PutStr(" | ")
          .PutStr(FormatTagToString(a.FormatTag))
          .PutStr(" (").PutU32(a.BitResolution).PutStr("bit/").PutU32(a.SubslotSize).PutStr("B)\n"
                  "      OUT EP 0x").PutHex(static_cast<uint64_t>(a.OutEpAddress), true, 2U)
          .PutStr(" MaxPkt=").PutU32(a.OutMaxPacketSize).PutStr("B bInterval=").PutU32(a.OutEpInterval)
          .PutStr(" | FB EP 0x").PutHex(static_cast<uint64_t>(a.FbEpAddress), true, 2U)
          .PutStr(" MaxPkt=").PutU32(a.FbMaxPacketSize).PutStr("B bInterval=").PutU32(a.FbEpInterval)
          .PutStr(" | LockDelay=").PutU32(a.LockDelayValue)
          .PutStr(" (units=").PutU32(a.LockDelayUnits).PutStr(")\n");
        FlushOut(sb);
    }
}

int CmdCaps(uint32_t deviceIndex) {
    NuddcClient client;
    std::string err;
    if (!client.Open(deviceIndex, false, err)) {
        WriteErrLine("[ERR] ", err.c_str());
        return 1;
    }

    NUDDC_CAPS_OUT caps{};
    if (!client.GetCaps(caps, err)) {
        WriteErrLine("[ERR] ", err.c_str());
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
    const uint64_t totalOutUrbs = s.ZeroCopyUrbCount + s.CopyFallbackUrbCount;

    StackBuf<1024> sb;
    sb.PutStr("=== WATERFALL NU-DDC Live Stats")
      .PutStr(intervalReset ? " [reset]" : "")
      .PutStr(" ===\nStream:\n  State          : ").PutStr(StreamStateToString(s.StreamState))
      .PutStr(" | Owner: ").PutStr(StreamOwnerToString(s.StreamOwner))
      .PutStr(" | Rate: ").PutU32(s.SampleRateHz)
      .PutStr(" Hz | Format: ").PutStr(FormatTagToString(s.FormatTag))
      .PutStr("\n  Frames / Pkts  : ").PutU64(s.TotalFramesSent)
      .PutStr(" frames / ").PutU64(s.TotalPacketsSent).PutStr(" packets\n"
              "DMA & Zero-Copy:\n"
              "  Zero-Copy URBs : ").PutU64(s.ZeroCopyUrbCount)
      .PutStr(" | Copy Fallback: ").PutU64(s.CopyFallbackUrbCount);
    if (totalOutUrbs > 0ULL) {
        const double zcPct = (100.0 * static_cast<double>(s.ZeroCopyUrbCount)) / static_cast<double>(totalOutUrbs);
        sb.PutStr(" (").PutFixed(zcPct, 2U).PutStr("% ZC)");
    }
    sb.PutStr("\n  Contiguous DMA : 0x").PutHex(static_cast<uint64_t>(s.ContiguousDmaFlags), true).PutStr(" (");
    FormatContiguousDmaFlagsTo(sb, s.ContiguousDmaFlags);
    sb.PutStr(")\nXRUN & USB Errors:\n"
              "  Ring Underrun  : ").PutU32(s.RingUnderrunCount)
      .PutStr(" | Dropped Pkts: ").PutU32(s.DroppedPacketCount)
      .PutStr(" | BadStartFrame: ").PutU32(s.BadStartFrameCount)
      .PutStr("\n  Last USBD Stat : 0x").PutHex(static_cast<uint64_t>(s.LastUsbdStatus), true, 8U)
      .PutStr("\nFeedback (samples/uFrame):\n"
              "  Counts         : valid=").PutU64(s.FeedbackValidCount)
      .PutStr(" invalid=").PutU32(s.FeedbackInvalidCount)
      .PutStr(" outlier=").PutU32(s.FeedbackOutlierCount)
      .PutStr(" spike_rej=").PutU32(s.FeedbackSpikeRejectedCount).PutChar('\n');
    FlushOut(sb);

    if (s.FeedbackValidCount > 0ULL) {
        sb.PutStr("  Last / Smooth  : ").PutFixed(fbLast, 5U).PutChar(' ');
        FormatPpmTagTo(sb, fbLast, s.SampleRateHz);
        sb.PutStr(" | smooth ").PutFixed(fbSmooth, 5U).PutChar(' ');
        FormatPpmTagTo(sb, fbSmooth, s.SampleRateHz);
        sb.PutChar('\n');
        if (hasIntervalMinMax) {
            sb.PutStr("  Min / Max      : ").PutFixed(fbMin, 5U)
              .PutStr(" / ").PutFixed(fbMax, 5U)
              .PutStr(" | MaxDelta: ").PutFixed(fbJitter, 5U).PutChar('\n');
        } else {
            sb.PutStr("  Min / Max      : (no samples in current interval)\n");
        }
    } else {
        sb.PutStr("  Values         : (no valid feedback yet)\n");
    }

    const bool leaseActive = (s.CurrentTuning.ExtFlags & NUDDC_EXT_STAT_TELEM_LEASE_ACTIVE) != 0U;
    const bool effFullTelem = (s.CurrentTuning.TelemetryMode == NUDDC_TELEM_FULL) || leaseActive;

    sb.PutStr("DPC & CPU:\n  Telemetry Mode : ").PutStr(TelemetryModeToString(s.CurrentTuning.TelemetryMode))
      .PutStr(leaseActive ? " [Lease Active: Full]" : "")
      .PutStr("\n  DPC Count      : ").PutU64(s.DpcCount)
      .PutStr("\n  DPC Time (us)  : last=").PutU32(s.DpcLastUs)
      .PutStr(" | avg=").PutFixedX100(s.DpcAvgUs_x100)
      .PutStr(" | max=").PutU32(s.DpcMaxUs)
      .PutStr("\n  Effective Core : CPU #").PutU32(s.LastDpcCpuCore)
      .PutStr(" | Migrations: ").PutU32(s.CoreMigrationCount)
      .PutStr(" | DebugEP0Polls: ").PutU32(s.Ep0DebugPollsSent).PutChar('\n');
    if (!effFullTelem) {
        sb.PutStr("  [Note] Silent telemetry active (1st-DPC core captured; QPC timing/migration skipped; use --watch or --telem 1).\n");
    }
    FlushOut(sb);

    if (liveAsio != nullptr) {
        const uint32_t reqCpu = liveAsio->RequestedAsioCpu;
        StackBuf<32> targetCpuStr;
        if (reqCpu == NUDDC_CPU_UNCHANGED) {
            targetCpuStr.PutStr("auto");
        } else {
            targetCpuStr.PutChar('#').PutU32(reqCpu);
        }
        if ((liveAsio->Flags & NUDDC_ASIO_INFO_FLAG_SHM_MAPPED) != 0U) {
            StackBuf<32> activeCpuStr;
            if (liveAsio->ActiveAsioCpuIndex == NUDDC_CPU_UNCHANGED) {
                activeCpuStr.PutStr("pending");
            } else {
                activeCpuStr.PutStr("CPU #").PutU32(liveAsio->ActiveAsioCpuIndex);
            }
            const bool noMmcssActive = (liveAsio->Flags & NUDDC_ASIO_INFO_FLAG_NO_MMCSS_ACTIVE) != 0U;
            sb.PutStr("  ASIO Runtime   : ").PutStr(activeCpuStr.CStr())
              .PutStr(" (target ").PutStr(targetCpuStr.CStr())
              .PutStr(", ").PutStr(noMmcssActive ? "NO-MMCSS" : "MMCSS")
              .PutStr(") | Buf=").PutU32(liveAsio->AsioBufferFrames)
              .PutStr(" fr | RingCap=").PutU32(liveAsio->RingCapacityFrames)
              .PutStr(" fr | LowWater=").PutU32(liveAsio->NotifyThresholdFrames)
              .PutStr(" fr | Blocks=").PutU64(liveAsio->ProducerBlocksDone).PutChar('\n');
        } else {
            sb.PutStr("  ASIO Runtime   : idle (SHM unmapped; target ").PutStr(targetCpuStr.CStr()).PutStr(")\n");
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
                sb.PutStr("  ASIO Scheduler : live=").PutStr(liveSched)
                  .PutStr(" | HKCU NoMmcssDedicatedCore=").PutU32(nmExists ? nmVal : 0U)
                  .PutStr(" (").PutStr(optInOn ? "opt-in ON"
                                               : (optInBad ? "OFF - invalid value; requires 1" : "OFF"))
                  .PutStr(")\n");
            }
        }
        FlushOut(sb);
    }

    PrintTuningSummary(s.CurrentTuning, s.SampleRateHz, liveAsio);
}

int CmdStats(uint32_t deviceIndex, int argc, char* argv[]) {
    bool watch = false;
    uint32_t watchMs = 1000U;
    bool reset = false;
    std::string parseErr;

    if (!ParseStatsArgs(argc, argv, watch, watchMs, reset, parseErr)) {
        WriteErrLine("[ERR] ", parseErr.c_str());
        return 1;
    }

    NuddcClient client;
    std::string err;
    /* Open write-capable handle in --watch mode so TelemetryMode=1 can be enabled & restored. */
    if (!client.Open(deviceIndex, watch, err)) {
        WriteErrLine("[ERR] ", err.c_str());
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
                        WriteOutStr("\n[INFO] Released FileObject TelemetryLease (Silent restored).\n");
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
                WriteErrLine("\n[INFO] ", "Device disconnected; skipping TelemetryMode restore.");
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
                StackBuf<128> sb;
                sb.PutStr("\n[INFO] Restored TelemetryMode=")
                  .PutStr(TelemetryModeToString(origTelemetryMode))
                  .PutStr(".\n");
                WriteOut(sb);
                std::fflush(stdout);
            } else {
                WriteErrLine("\n[WARN] Failed to restore TelemetryMode: ", restoreErr.c_str());
            }
        }
    } telemGuard(client);

    if (watch) {
        NUDDC_STATS_OUT initStats{};
        if (!client.GetStats(false, initStats, err)) {
            WriteErrLine("[ERR] ", err.c_str());
            return 1;
        }
        telemGuard.fallbackTuning = initStats.CurrentTuning;
        telemGuard.origTelemetryMode = initStats.CurrentTuning.TelemetryMode;
        if (initStats.CurrentTuning.TelemetryMode != NUDDC_TELEM_FULL) {
            std::string leaseErr;
            if (client.SetTelemetryLease(true, leaseErr)) {
                telemGuard.leaseHeld = true;
                WriteOutStr("[INFO] Acquired FileObject TelemetryLease for --watch "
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
                    StackBuf<192> sb;
                    sb.PutStr("[INFO] Temporarily enabled TelemetryMode=1 (Full, legacy fallback) for --watch "
                              "(will restore to ")
                      .PutStr(TelemetryModeToString(telemGuard.origTelemetryMode))
                      .PutStr(" on exit/Ctrl+C).\n\n");
                    WriteOut(sb);
                } else {
                    WriteErrLine("[WARN] Could not temporarily enable full telemetry: ", err.c_str());
                }
            } else {
                WriteErrLine("[WARN] Could not acquire TelemetryLease: ", leaseErr.c_str());
            }
        }
    }

    HANDLE hCancel = watch ? GetCancelEventHandle() : nullptr;
    do {
        NUDDC_STATS_OUT stats{};
        if (!client.GetStats(reset, stats, err)) {
            WriteErrLine("[ERR] ", err.c_str());
            return 1;
        }
        NUDDC_ASIO_INFO_OUT asioInfo{};
        std::string asioErr;
        const bool hasAsioInfo = client.GetAsioInfo(asioInfo, asioErr);
        PrintStatsSnapshot(stats, reset, hasAsioInfo ? &asioInfo : nullptr);
        std::fflush(stdout);
        if (watch && !g_cancelRequested.load(std::memory_order_acquire)) {
            WriteOutStr("\n");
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
            WriteErrLine("[ERR] ", dryErr.c_str());
            return 1;
        }
    }

    NuddcClient client;
    std::string err;
    if (!client.Open(deviceIndex, argc > 0, err)) {
        WriteErrLine("[ERR] ", err.c_str());
        return 1;
    }

    NUDDC_STATS_OUT stats{};
    if (!client.GetStats(false, stats, err)) {
        WriteErrLine("[ERR] ", err.c_str());
        return 1;
    }

    if (argc == 0) {
        NUDDC_ASIO_INFO_OUT asioInfo{};
        std::string asioErr;
        const bool hasAsioInfo = client.GetAsioInfo(asioInfo, asioErr);
        StackBuf<128> sb;
        sb.PutStr("=== Current Live Tuning (").PutU32(stats.SampleRateHz)
          .PutStr(" Hz, Owner: ").PutStr(StreamOwnerToString(stats.StreamOwner)).PutStr(") ===\n");
        WriteOut(sb);
        PrintTuningSummary(stats.CurrentTuning, stats.SampleRateHz, hasAsioInfo ? &asioInfo : nullptr);
        return 0;
    }

    NUDDC_TUNING_PARAMS req = stats.CurrentTuning;
    bool modified = false;
    bool touchedAsioOnly = false;
    std::string parseErr;
    if (!ParseTuneArgs(argc, argv, req, modified, touchedAsioOnly, parseErr)) {
        WriteErrLine("[ERR] ", parseErr.c_str());
        return 1;
    }

    NUDDC_TUNING_PARAMS eff{};
    if (!client.SetTuningLive(req, eff, err)) {
        WriteErrLine("[ERR] ", err.c_str());
        return 1;
    }

    NUDDC_ASIO_INFO_OUT asioInfo{};
    std::string asioErr;
    const bool hasAsioInfo = client.GetAsioInfo(asioInfo, asioErr);

    {
        StackBuf<128> sb;
        sb.PutStr("=== Applied Live Tuning (").PutU32(stats.SampleRateHz)
          .PutStr(" Hz, Owner: ").PutStr(StreamOwnerToString(stats.StreamOwner)).PutStr(") ===\n");
        WriteOut(sb);
    }
    PrintTuningSummary(eff, stats.SampleRateHz, hasAsioInfo ? &asioInfo : nullptr);
    if (touchedAsioOnly && stats.StreamOwner == NUDDC_OWNER_WASAPI) {
        WriteOutStr("[NOTE] --asio-cpu / --simd / --batch are ASIO-only settings; "
                    "stored for next ASIO stream (active WASAPI playback unaffected).\n");
    }
    PrintDriverClampNote(eff.ClampedFlags);
    return 0;
}

int CmdPreset(uint32_t deviceIndex, int argc, char* argv[]) {
    TuningPreset preset = TuningPreset::UltraQuiet;
    bool saveBuffer = false;
    bool keepTelemetry = false;
    std::string parseErr;

    if (!ParsePresetArgs(argc, argv, preset, saveBuffer, keepTelemetry, parseErr)) {
        WriteErrLine("[ERR] ", parseErr.c_str());
        return 1;
    }

    NuddcClient client;
    std::string err;
    if (!client.Open(deviceIndex, true, err)) {
        WriteErrLine("[ERR] ", err.c_str());
        return 1;
    }

    NUDDC_STATS_OUT stats{};
    if (!client.GetStats(false, stats, err)) {
        WriteErrLine("[ERR] ", err.c_str());
        return 1;
    }

    NUDDC_TUNING_PARAMS req{};
    BuildLivePresetRequest(preset, stats.SampleRateHz, stats.CurrentTuning, keepTelemetry, req);

    NUDDC_TUNING_PARAMS eff{};
    if (!client.SetTuningLive(req, eff, err)) {
        WriteErrLine("[ERR] ", err.c_str());
        return 1;
    }

    NUDDC_ASIO_INFO_OUT asioInfo{};
    std::string asioErr;
    const bool hasAsioInfo = client.GetAsioInfo(asioInfo, asioErr);

    {
        StackBuf<160> sb;
        sb.PutStr("=== Applied Preset: ").PutStr(TuningPresetToString(preset))
          .PutStr(" (").PutU32(stats.SampleRateHz)
          .PutStr(" Hz, Owner: ").PutStr(StreamOwnerToString(stats.StreamOwner)).PutStr(") ===\n");
        WriteOut(sb);
    }
    PrintTuningSummary(eff, stats.SampleRateHz, hasAsioInfo ? &asioInfo : nullptr);
    PrintDriverClampNote(eff.ClampedFlags);

    const uint32_t recBuf = PresetRecommendedBufferFrames(preset);
    {
        StackBuf<160> sb;
        sb.PutStr("Recommended ASIO Buffer : ").PutStr(PresetRecommendedBufferLabel(preset)).PutChar('\n');
        WriteOut(sb);
    }
    if (saveBuffer) {
        if (!WritePreferredBufferFrames(recBuf, err)) {
            WriteErrLine("[ERR] Failed to save HKCU buffer setting: ", err.c_str());
            return 1;
        }
        StackBuf<256> sb;
        sb.PutStr("[OK] Saved HKCU\\Software\\NuddcUnofficial\\PreferredBufferFrames = ");
        FormatBufferSettingTo(sb, true, recBuf);
        sb.PutStr("\n     Restart ASIO stream (next createBuffers) for the player to adopt the buffer size.\n");
        WriteOut(sb);
    } else {
        if (recBuf == 0U) {
            WriteOutStr("[TIP] Pass --save-buffer or run 'nuddc-ctl buffer --frames auto' "
                        "to persist ASIO buffer size in HKCU.\n");
        } else {
            StackBuf<160> sb;
            sb.PutStr("[TIP] Pass --save-buffer or run 'nuddc-ctl buffer --frames ")
              .PutU32(recBuf)
              .PutStr("' to persist ASIO buffer size in HKCU.\n");
            WriteOut(sb);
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
                WriteErrLine("[ERR] ", "Missing value for --frames (expected 'auto', 'harmonic', 'harmonic-long', or 64..8192 multiple of 8).");
                return 1;
            }
            const char* val = argv[++i];
            std::string parseErr;
            if (!ParseBufferFramesArg(val, targetFrames, parseErr)) {
                WriteErrLine("[ERR] ", parseErr.c_str());
                return 1;
            }
            hasFrames = true;
        } else {
            WriteErrLine("[ERR] Unknown buffer option: ", opt);
            return 1;
        }
    }

    if (!hasFrames) {
        show = true;
    }

    std::string err;
    if (hasFrames) {
        if (!WritePreferredBufferFrames(targetFrames, err)) {
            WriteErrLine("[ERR] ", err.c_str());
            return 1;
        }
        StackBuf<320> sb;
        sb.PutStr("=== Updated HKCU Preferred ASIO Buffer ===\n"
                  "Key   : HKCU\\Software\\NuddcUnofficial\n"
                  "Value : PreferredBufferFrames = ");
        FormatBufferSettingTo(sb, true, targetFrames);
        sb.PutStr("\nNote  : Applies on next ASIO createBuffers() (x64 & x86 shared, no UAC required).\n");
        WriteOut(sb);
    }

    if (show) {
        bool exists = false;
        uint32_t currentFrames = 0U;
        if (!ReadPreferredBufferFrames(exists, currentFrames, err)) {
            WriteErrLine("[ERR] ", err.c_str());
            return 1;
        }
        StackBuf<256> sb;
        sb.PutStr("=== Current HKCU Preferred ASIO Buffer ===\n"
                  "Key   : HKCU\\Software\\NuddcUnofficial\n"
                  "Value : PreferredBufferFrames = ");
        FormatBufferSettingTo(sb, exists, currentFrames);
        sb.PutChar('\n');
        WriteOut(sb);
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

bool QueryRegBinaryU64Open(HKEY hKey, const wchar_t* valueName, uint64_t& outVal, bool* outHasUpperGroupBits = nullptr) {
    outVal = 0ULL;
    if (outHasUpperGroupBits != nullptr) {
        *outHasUpperGroupBits = false;
    }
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
    if (outHasUpperGroupBits != nullptr && cb > 8U) {
        for (size_t b = 8U; b < static_cast<size_t>(cb); ++b) {
            if (buf[b] != 0U) {
                *outHasUpperGroupBits = true;
                break;
            }
        }
    }
    return true;
}

struct DiagEmitter {
    uint32_t warnCount = 0U;
    uint32_t errCount  = 0U;

    void Emit(const char* tag, const char* msg) const noexcept {
        WriteOutStr(tag);
        WriteOutStr(msg);
        WriteOutStr("\n");
    }
    void Ok(const char* msg) const noexcept { Emit("[OK]   ", msg); }
    void Info(const char* msg) const noexcept { Emit("[INFO] ", msg); }
    void Warn(const char* msg) noexcept { ++warnCount; Emit("[WARN] ", msg); }
    void Fail(const char* msg) noexcept { ++errCount; Emit("[ERR]  ", msg); }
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

    StackBuf<768> sb;

    sb.PutStr("=== NU-DDC Unofficial Driver Diagnostic Report (nuddc-ctl v")
      .PutStr(kCtlVersionStr)
      .PutStr(") ===\n");
    FlushOut(sb);

    /* 0. Live kernel version, IOCTL parity, TESTSIGNING, COM & stale-DLL audit */
    uint32_t expectedDpcCore  = NUDDC_CPU_UNCHANGED;
    bool     hasPinnedXhciIrq = false;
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
        sb.Reset();
        sb.PutStr("ASIO COM InprocServer32: ");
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
            if (vi > 0) { sb.PutStr(" | "); }
            sb.PutStr(comLabels[vi]).PutStr((exists && tmOk) ? "=OK" : (exists ? "=TM_MISMATCH" : "=MISSING"));
            if (!exists || !tmOk) { comAllOk = false; }
        }
        sb.PutChar('.');
        if (comAllOk) { ok(sb.CStr()); } else { warn(sb.CStr()); }

        std::wstring oldPattern = ResolveAsioInstallDir();
        oldPattern += L"\\nuddc_asio*.dll.old.*";
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW(oldPattern.c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            uint32_t oldCount = 0U;
            std::string firstOld = WideToUtf8(fd.cFileName);
            do { ++oldCount; } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
            sb.Reset();
            sb.PutStr("Leftover locked ASIO DLL backup(s) detected (").PutU32(oldCount)
              .PutStr(", e.g. ").PutStr(firstOld.c_str())
              .PutStr("): close & reopen audio players to load upgraded DLL!");
            warn(sb.CStr());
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
                sb.Reset();
                sb.PutStr("Live PnP Driver: v").PutStr(drvVerUtf8.empty() ? "unknown" : drvVerUtf8.c_str())
                  .PutStr(" (").PutStr(infPathUtf8.empty() ? "unknown" : infPathUtf8.c_str()).PutStr(").");
                if (drvVerUtf8 == kCtlVersionStr) {
                    ok(sb.CStr());
                } else {
                    warn(sb.CStr());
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
                sb.Reset();
                sb.PutStr("USB power-saving flags enabled on NU-DDC (EPM=").PutU32(static_cast<uint32_t>(epm))
                  .PutStr(", SS=").PutU32(static_cast<uint32_t>(ss))
                  .PutStr(", D3Idle=").PutU32(static_cast<uint32_t>(d3Idle)).PutStr(").");
                warn(sb.CStr());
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
                bool hasUpperGroupBits = false;
                HKEY hAffKey = nullptr;
                if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, affKey.c_str(), 0,
                                  KEY_QUERY_VALUE, &hAffKey) == ERROR_SUCCESS) {
                    hasDevPolicy = ReadRegDwordFromKey(hAffKey, L"DevicePolicy", devPolicy);
                    hasAffMask   = QueryRegBinaryU64Open(hAffKey, L"AssignmentSetOverride", affMask, &hasUpperGroupBits);
                    RegCloseKey(hAffKey);
                }
                const std::string pciUtf8 = WideToUtf8(pciId);
                sb.Reset();
                sb.PutStr("USB Host (idle-safe): ").PutStr(pciUtf8.c_str())
                  .PutStr(" | Hub siblings=").PutU32(siblingCount)
                  .PutStr(" | IRQ Affinity=");
                if (hasDevPolicy && devPolicy == 4U && hasAffMask) {
                    if (hasUpperGroupBits) {
                        sb.PutStr("Pinned (Policy=4, multi-group, Group0Mask=0x")
                          .PutHex(affMask, true)
                          .PutStr(").");
                    } else {
                        uint32_t pinnedCore = 0U;
                        sb.PutStr("Pinned (Policy=4, Mask=0x").PutHex(affMask, true);
                        if (TryResolvePinnedSingleCpuFromMask(affMask, pinnedCore)) {
                            expectedDpcCore  = pinnedCore;
                            hasPinnedXhciIrq = true;
                            sb.PutStr(", CPU #").PutU32(pinnedCore);
                        }
                        sb.PutStr(").");
                    }
                } else {
                    sb.PutStr("Default (OS scheduler).");
                }
                ok(sb.CStr());
            }
        }
    }
    if (!hasPinnedXhciIrq &&
        stats.StreamState == NUDDC_STATE_RUNNING &&
        stats.DpcCount > 0ULL &&
        stats.LastDpcCpuCore < 64U) {
        expectedDpcCore = stats.LastDpcCpuCore;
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
        sb.Reset();
        sb.PutStr("Unexpected USB ID: VID=0x").PutHex(static_cast<uint64_t>(caps.VendorId), false)
          .PutStr(" PID=0x").PutHex(static_cast<uint64_t>(caps.ProductId), false);
        warn(sb.CStr());
    }

    if (caps.AcInterfaceNumber == 0 && caps.ClockSelectorId == 40 &&
        caps.ClockSourceId == 41 && caps.FeatureUnitId == 10 &&
        caps.DfuInterfaceNumber == 2) {
        ok("UAC2 topology verified (AC=0, Sel=40, Clk=41, FU=10, DFU=2 isolated).");
    } else {
        sb.Reset();
        sb.PutStr("Topology differs from NU-DDC profile (AC=").PutU32(caps.AcInterfaceNumber)
          .PutStr(", Sel=").PutU32(caps.ClockSelectorId)
          .PutStr(", Clk=").PutU32(caps.ClockSourceId)
          .PutStr(", FU=").PutU32(caps.FeatureUnitId)
          .PutStr(", DFU=").PutU32(caps.DfuInterfaceNumber).PutStr(").");
        warn(sb.CStr());
    }

    const bool fuVerified =
        ((caps.FuInitNormalized & NUDDC_FU_NORM_VERIFIED_OK) != 0U) ||
        ((caps.FuInitNormalized & (NUDDC_FU_NORM_UNMUTED | NUDDC_FU_NORM_VOL_RESET_0DB)) ==
         (NUDDC_FU_NORM_UNMUTED | NUDDC_FU_NORM_VOL_RESET_0DB));
    if (fuVerified) {
        sb.Reset();
        sb.PutStr("Feature Unit 10 bit-perfect guard active (flags=0x")
          .PutHex(static_cast<uint64_t>(caps.FuInitNormalized), false).PutStr(").");
        ok(sb.CStr());
    } else {
        sb.Reset();
        sb.PutStr("Feature Unit 10 normalization not verified (FuInitNormalized=0x")
          .PutHex(static_cast<uint64_t>(caps.FuInitNormalized), false).PutStr(").");
        warn(sb.CStr());
    }

    /* 2. Stream & USB error checks */
    if (stats.StreamState == NUDDC_STATE_ERROR) {
        sb.Reset();
        sb.PutStr("Stream is in ERROR state (Owner: ")
          .PutStr(StreamOwnerToString(stats.StreamOwner)).PutStr(").");
        fail(sb.CStr());
    } else {
        sb.Reset();
        sb.PutStr("Stream state: ").PutStr(StreamStateToString(stats.StreamState))
          .PutStr(" (Owner: ").PutStr(StreamOwnerToString(stats.StreamOwner))
          .PutStr(", ").PutU32(stats.SampleRateHz)
          .PutStr(" Hz, ").PutStr(FormatTagToString(stats.FormatTag)).PutStr(").");
        ok(sb.CStr());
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
            sb.Reset();
            sb.PutStr("Zero active XRUN (stopped-stream cancel artifact ignored: Dropped=")
              .PutU32(stats.DroppedPacketCount)
              .PutStr(", LastUsbdStatus=0x").PutHex(static_cast<uint64_t>(stats.LastUsbdStatus), true, 8U)
              .PutStr(").");
            ok(sb.CStr());
        }
    } else {
        sb.Reset();
        sb.PutStr("Stream errors detected: Underrun=").PutU32(stats.RingUnderrunCount)
          .PutStr(", Dropped=").PutU32(stats.DroppedPacketCount)
          .PutStr(", BadStartFrame=").PutU32(stats.BadStartFrameCount)
          .PutStr(", LastUsbdStatus=0x").PutHex(static_cast<uint64_t>(stats.LastUsbdStatus), true);
        warn(sb.CStr());
    }

    /* 3. Zero-Copy, Contiguous DMA, <4GB DMA, 64KB WaveRT & Chained MDL checks */
    const NUDDC_TUNING_PARAMS& t = stats.CurrentTuning;
    {
        const uint64_t totalUrbs = stats.ZeroCopyUrbCount + stats.CopyFallbackUrbCount;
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

        sb.Reset();
        sb.PutStr("DMA Zero-Copy=").PutU32(t.ZeroCopyMode)
          .PutStr(" (zc_urbs=").PutU64(stats.ZeroCopyUrbCount)
          .PutStr(", copy_fallback=").PutU64(stats.CopyFallbackUrbCount);
        if (totalUrbs > 0ULL) {
            const double pct = (100.0 * static_cast<double>(stats.ZeroCopyUrbCount)) /
                               static_cast<double>(totalUrbs);
            sb.PutStr(", ").PutFixed(pct, 2U).PutStr("% ZC");
        }
        sb.PutStr("), ContiguousDma=0x").PutHex(static_cast<uint64_t>(stats.ContiguousDmaFlags), true).PutStr(" (");
        FormatContiguousDmaFlagsTo(sb, stats.ContiguousDmaFlags);
        sb.PutStr(").");
        if (nonContigWarn) {
            sb.PutStr(" (Non-contiguous fallback occurred.)");
            warn(sb.CStr());
        } else {
            ok(sb.CStr());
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
                sb.Reset();
                if (asioZcShm64) {
                    sb.PutStr("xHCI DMA: Pools <4GB (");
                    FormatContiguousDmaFlagsTo(sb, presentBelow4Gb);
                    sb.PutStr("); ASIO Zero-Copy SHM uses native 64-bit SG DMA (ZwCreateSection).");
                } else {
                    const uint32_t displayBelow4Gb =
                        (stats.StreamOwner == NUDDC_OWNER_WASAPI)
                            ? presentBelow4Gb
                            : (presentBelow4Gb | (stats.ContiguousDmaFlags & NUDDC_DMA_FLAG_SHM_BELOW_4GB));
                    sb.PutStr("xHCI <4GB physical DMA: ACTIVE (");
                    FormatContiguousDmaFlagsTo(sb, displayBelow4Gb);
                    sb.PutStr(").");
                }
                ok(sb.CStr());
            } else {
                sb.Reset();
                sb.PutStr("xHCI DMA: Using 64-bit physical DMA (>4GB fallback; present=0x")
                  .PutHex(static_cast<uint64_t>(presentBelow4Gb), true)
                  .PutStr(", preferred=0x")
                  .PutHex(static_cast<uint64_t>(expectedBelow4Gb), true).PutStr(").");
                ok(sb.CStr());
            }
        } else {
            const uint32_t anyBelow4Gb =
                stats.ContiguousDmaFlags &
                (NUDDC_DMA_FLAG_SHM_BELOW_4GB | NUDDC_DMA_FLAG_OUT_BELOW_4GB |
                 NUDDC_DMA_FLAG_WASAPI_BELOW_4GB | NUDDC_DMA_FLAG_FB_BELOW_4GB);
            if (anyBelow4Gb != 0U) {
                sb.Reset();
                sb.PutStr("xHCI <4GB physical DMA: READY (");
                FormatContiguousDmaFlagsTo(sb, anyBelow4Gb);
                sb.PutStr(").");
                ok(sb.CStr());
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
            sb.Reset();
            sb.PutStr("Chained MDL (100% Zero-Copy wrap): ENABLED (standby; xHCI capability=")
              .PutStr(capChained ? "SUPPORTED" : "NOT SUPPORTED").PutStr(").");
            ok(sb.CStr());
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
        sb.Reset();
        sb.PutStr("Feedback filter=").PutStr(FbFilterModeToString(t.FeedbackFilterMode))
          .PutStr(", fb_urb=").PutU32(t.EffectiveFbUrbMs)
          .PutStr("ms, fb_align=").PutU32(t.FbPhaseAlign)
          .PutStr(", valid=").PutU64(stats.FeedbackValidCount)
          .PutStr(", smoothed=").PutFixed(smooth, 5U).PutChar(' ');
        FormatPpmTagTo(sb, smooth, stats.SampleRateHz);
        sb.PutStr(", invalid=").PutU32(stats.FeedbackInvalidCount)
          .PutStr(", outlier=").PutU32(stats.FeedbackOutlierCount)
          .PutStr(", spike_rej=").PutU32(stats.FeedbackSpikeRejectedCount).PutChar('.');
        const uint64_t fbSpikeDenom =
            stats.FeedbackValidCount + static_cast<uint64_t>(stats.FeedbackSpikeRejectedCount);
        const bool excessiveSpikes =
            (stats.FeedbackSpikeRejectedCount > 10U) &&
            (fbSpikeDenom > 0ULL) &&
            (static_cast<uint64_t>(stats.FeedbackSpikeRejectedCount) * 20ULL > fbSpikeDenom);
        const double absPpm = (ppm < 0.0) ? -ppm : ppm;
        if ((hasRate && absPpm > 500.0) || stats.FeedbackInvalidCount > 0U ||
            stats.FeedbackOutlierCount > 0U || excessiveSpikes) {
            warn(sb.CStr());
        } else {
            ok(sb.CStr());
        }
    } else {
        sb.Reset();
        sb.PutStr("Feedback configured: filter=").PutStr(FbFilterModeToString(t.FeedbackFilterMode))
          .PutStr(", fb_urb=").PutU32(t.EffectiveFbUrbMs)
          .PutStr("ms, fb_align=").PutU32(t.FbPhaseAlign).PutStr(" (no samples yet).");
        ok(sb.CStr());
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
        sb.Reset();
        sb.PutStr("ExtFlags=0x").PutHex(static_cast<uint64_t>(t.ExtFlags), true, 4U).PutStr(" (");
        FormatExtFlagsTo(sb, t.ExtFlags);
        sb.PutStr(") | PpmCache=").PutStr(ppmState)
          .PutStr(" | CrystalLock=").PutStr(crystalState)
          .PutStr(" | Type2=").PutStr(type2Active ? "ACTIVE" : "standby")
          .PutStr(" | RateChangePreroll=").PutU32(static_cast<uint32_t>(t.RateChangePrerollMs)).PutStr(" ms.");
        ok(sb.CStr());
    }

    /* 5. DPC, Telemetry, ASIO SIMD, Batch & Live ASIO Runtime (IOCTL 0x808) checks */
    bool diagBufExists = false;
    uint32_t diagPrefFrames = 0U;
    std::string diagRegErr;
    const bool diagBufReadOk = ReadPreferredBufferFrames(diagBufExists, diagPrefFrames, diagRegErr);
    {
        sb.Reset();
        sb.PutStr("Telemetry=").PutStr(TelemetryModeToString(t.TelemetryMode))
          .PutStr(", ASIO SIMD=").PutStr(SimdModeToString(t.AsioSimdMode))
          .PutStr(", ASIO Batch=");
        FormatBatchSummaryTo(sb, t, stats.SampleRateHz, hasAsioInfo ? &asioInfo : nullptr,
                             &diagBufExists, diagPrefFrames);
        sb.PutChar('.');
        ok(sb.CStr());

        /* Query OS4-1 CPU topology before ASIO Runtime so logicalCpuCount stays consistent across both checks */
        const CpuTopologySnapshot cpuTopo = QueryCpuTopologySnapshot();

        if (hasAsioInfo) {
            const uint32_t targetAsioCpu = asioInfo.RequestedAsioCpu;
            StackBuf<32> targetStr;
            if (targetAsioCpu == NUDDC_CPU_UNCHANGED) {
                targetStr.PutStr("auto");
            } else {
                targetStr.PutChar('#').PutU32(targetAsioCpu);
            }
            if ((asioInfo.Flags & NUDDC_ASIO_INFO_FLAG_SHM_MAPPED) != 0U) {
                const bool activeOwner = (asioInfo.Flags & NUDDC_ASIO_INFO_FLAG_ACTIVE_OWNER) != 0U;
                StackBuf<32> workerCpuStr;
                if (asioInfo.ActiveAsioCpuIndex == NUDDC_CPU_UNCHANGED) {
                    workerCpuStr.PutStr("pending");
                } else {
                    workerCpuStr.PutStr("CPU #").PutU32(asioInfo.ActiveAsioCpuIndex);
                }
                const AsioCpuDiagSeverity cpuDiag = ClassifyLiveAsioCpuDiag(
                    streamRunning, activeOwner, asioInfo.ActiveAsioCpuIndex,
                    targetAsioCpu, expectedDpcCore, cpuTopo.logicalCpuCount);
                const char* cpuNote = "";
                if (cpuDiag == AsioCpuDiagSeverity::Info) {
                    cpuNote = "; auto-follow";
                } else if (cpuDiag == AsioCpuDiagSeverity::Warn) {
                    if (asioInfo.ActiveAsioCpuIndex >= 64U) {
                        cpuNote = "; invalid CPU";
                    } else if (asioInfo.ActiveAsioCpuIndex == 0U) {
                        cpuNote = (expectedDpcCore == 0U)
                            ? "; COLLIDES with OS/xHCI DPC CPU #0"
                            : "; COLLIDES with OS CPU #0";
                    } else if (expectedDpcCore < 64U && asioInfo.ActiveAsioCpuIndex == expectedDpcCore) {
                        cpuNote = "; COLLIDES with xHCI DPC core";
                    } else {
                        cpuNote = "; CPU mismatch";
                    }
                }
                const bool noMmcssActive = (asioInfo.Flags & NUDDC_ASIO_INFO_FLAG_NO_MMCSS_ACTIVE) != 0U;
                sb.Reset();
                sb.PutStr("ASIO Runtime (IOCTL 0x808): ")
                  .PutStr(activeOwner ? "ACTIVE_OWNER" : "SHM_MAPPED")
                  .PutStr(" | Worker=").PutStr(workerCpuStr.CStr())
                  .PutStr(" (target ").PutStr(targetStr.CStr()).PutStr(cpuNote)
                  .PutStr(") | Sched=").PutStr(noMmcssActive ? "NO-MMCSS" : "MMCSS")
                  .PutStr(" | Buf=").PutU32(asioInfo.AsioBufferFrames)
                  .PutStr(" fr | RingCap=").PutU32(asioInfo.RingCapacityFrames)
                  .PutStr(" fr | LowWater=").PutU32(asioInfo.NotifyThresholdFrames).PutStr(" fr.");
                if (cpuDiag == AsioCpuDiagSeverity::Warn) {
                    warn(sb.CStr());
                } else if (cpuDiag == AsioCpuDiagSeverity::Info) {
                    info(sb.CStr());
                } else {
                    ok(sb.CStr());
                }
            } else {
                sb.Reset();
                sb.PutStr("ASIO Runtime (IOCTL 0x808): idle (SHM unmapped; target ")
                  .PutStr(targetStr.CStr()).PutStr(").");
                ok(sb.CStr());
            }
        }

        /* OS4-1 CPU topology & dynamic xHCI DPC / ASIO core separation diagnostic */
        {
            const bool hasLiveAsioCpuForTopo =
                hasAsioInfo &&
                streamRunning &&
                ((asioInfo.Flags & NUDDC_ASIO_INFO_FLAG_SHM_MAPPED) != 0U) &&
                ((asioInfo.Flags & NUDDC_ASIO_INFO_FLAG_ACTIVE_OWNER) != 0U) &&
                (asioInfo.ActiveAsioCpuIndex < 64U);
            const uint32_t targetAsioCpuForTopo =
                hasAsioInfo ? asioInfo.RequestedAsioCpu : t.TargetAsioCpuIndex;
            const CpuTopologyDiagResult topoDiag = EvaluateCpuTopologyDiag(
                cpuTopo,
                targetAsioCpuForTopo,
                hasLiveAsioCpuForTopo,
                hasLiveAsioCpuForTopo ? asioInfo.ActiveAsioCpuIndex : 0U,
                false,
                expectedDpcCore);
            if (topoDiag.isWarn) {
                warn(topoDiag.summary.c_str());
            } else if (topoDiag.isInfo) {
                info(topoDiag.summary.c_str());
            } else {
                ok(topoDiag.summary.c_str());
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
            sb.Reset();
            sb.PutStr("Silent telemetry active (DpcCount=").PutU64(stats.DpcCount)
              .PutStr(", 1st-DPC core=CPU #").PutU32(stats.LastDpcCpuCore)
              .PutStr("; QPC timing skipped).");
            ok(sb.CStr());
        } else {
            ok("Silent telemetry active (DpcCount=0, stream idle; 1st-DPC core captures on playback).");
        }
    } else if (stats.DpcCount > 0ULL) {
        const bool hasFullTelemSamples =
            (stats.DpcLastUs > 0U || stats.DpcMaxUs > 0U || stats.DpcAvgUs_x100 > 0U);
        if (!hasFullTelemSamples) {
            sb.Reset();
            sb.PutStr("Full telemetry enabled (DpcCount=").PutU64(stats.DpcCount)
              .PutStr(" from prior silent playback; awaiting live full-telemetry DPC samples).");
            ok(sb.CStr());
        } else {
            const bool dpcWarn = (stats.DpcMaxUs >= 500U);
            sb.Reset();
            sb.PutStr("DPC count=").PutU64(stats.DpcCount)
              .PutStr(", last=").PutU32(stats.DpcLastUs)
              .PutStr(" us, avg=").PutFixedX100(stats.DpcAvgUs_x100)
              .PutStr(" us, max=").PutU32(stats.DpcMaxUs)
              .PutStr(" us, core=CPU #").PutU32(stats.LastDpcCpuCore)
              .PutStr(", migrations=").PutU32(stats.CoreMigrationCount).PutChar('.');
            if (dpcWarn) {
                sb.PutStr(" (High peak DPC latency >= 500 us).");
                warn(sb.CStr());
            } else {
                ok(sb.CStr());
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
        sb.Reset();
        sb.PutStr("Debug EP0 polling activity detected (interval=").PutU32(t.DebugEp0PollMs)
          .PutStr(" ms, sent=").PutU32(stats.Ep0DebugPollsSent)
          .PutStr("). EP0 polling must remain 0 (silent) for clean playback.");
        warn(sb.CStr());
    } else {
        ok("Streaming EP0 silence verified (DebugEp0PollMs=0, polls=0).");
    }

    /* 7. HKCU Preferred ASIO Buffer & NO-MMCSS opt-in check */
    {
        if (!diagBufReadOk) {
            sb.Reset();
            sb.PutStr("HKCU PreferredBufferFrames read failed: ").PutStr(diagRegErr.c_str());
            warn(sb.CStr());
        } else {
            sb.Reset();
            sb.PutStr("HKCU PreferredBufferFrames=");
            FormatBufferSettingTo(sb, diagBufExists, diagPrefFrames);
            if (diagBufExists && !IsValidPreferredBufferFrames(diagPrefFrames)) {
                warn(sb.CStr());
            } else {
                ok(sb.CStr());
            }
        }

        bool nmExists = false;
        uint32_t nmVal = 0U;
        std::string nmErr;
        if (!ReadHkcuDwordValue(kRegNoMmcssValue, nmExists, nmVal, nmErr)) {
            sb.Reset();
            sb.PutStr("HKCU NoMmcssDedicatedCore read failed: ").PutStr(nmErr.c_str());
            warn(sb.CStr());
        } else {
            const bool optInOn  = nmExists && (nmVal == 1U);
            const bool optInBad = nmExists && (nmVal > 1U);
            const char* liveSched =
                (hasAsioInfo && (asioInfo.Flags & NUDDC_ASIO_INFO_FLAG_SHM_MAPPED) != 0U)
                    ? (((asioInfo.Flags & NUDDC_ASIO_INFO_FLAG_NO_MMCSS_ACTIVE) != 0U)
                           ? "NO-MMCSS"
                           : "MMCSS")
                    : "idle";
            sb.Reset();
            sb.PutStr("HKCU NoMmcssDedicatedCore=").PutU32(nmExists ? nmVal : 0U)
              .PutStr(" (").PutStr(optInOn ? "opt-in ON"
                                           : (optInBad ? "OFF - invalid DWORD; requires 1" : "OFF - default safe MMCSS"))
              .PutStr(") | Live ASIO Scheduler=").PutStr(liveSched).PutChar('.');
            if (optInBad) { warn(sb.CStr()); } else { ok(sb.CStr()); }
        }
    }

    sb.Reset();
    sb.PutStr("\nOverall: ");
    if (emit.errCount > 0U) {
        sb.PutStr("ERRORS (").PutU32(emit.errCount).PutStr(" error, ").PutU32(emit.warnCount).PutStr(" warning)\n");
        WriteOut(sb);
        return 2;
    }
    if (emit.warnCount > 0U) {
        sb.PutStr("WARNINGS (").PutU32(emit.warnCount).PutStr(" warning)\n");
        WriteOut(sb);
        return 0;
    }
    sb.PutStr("HEALTHY (0 errors, 0 warnings)\n");
    WriteOut(sb);
    return 0;
}

int CmdDiag(uint32_t deviceIndex) {
    NuddcClient client;
    std::string err;
    if (!client.Open(deviceIndex, false, err)) {
        WriteErrLine("[ERR] ", err.c_str());
        return 1;
    }

    NUDDC_CAPS_OUT caps{};
    NUDDC_STATS_OUT stats{};
    if (!client.GetCaps(caps, err)) {
        WriteErrLine("[ERR] ", err.c_str());
        return 1;
    }
    if (!client.GetStats(false, stats, err)) {
        WriteErrLine("[ERR] ", err.c_str());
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
        WriteErrLine("[ERR] ", err.c_str());
        return 1;
    }

    NUDDC_CAPS_OUT caps{};
    if (!client.GetCaps(caps, err)) {
        WriteErrLine("[ERR] ", err.c_str());
        return 1;
    }

    NUDDC_STATS_OUT stats{};
    if (!client.GetStats(false, stats, err)) {
        WriteErrLine("[ERR] ", err.c_str());
        return 1;
    }

    NUDDC_ASIO_INFO_OUT asioInfo{};
    std::string asioInfoErr;
    const bool hasAsioInfo = client.GetAsioInfo(asioInfo, asioInfoErr);
    const DWORD asioInfoWinErr = client.LastWin32Error();

    std::string leaseProbeErr;
    const bool leaseProbeOk = client.SetTelemetryLease(false, leaseProbeErr);
    const DWORD leaseProbeWinErr = client.LastWin32Error();

    WriteOutStr("<<<NUDDC_SNAPSHOT_CAPS>>>\n");
    PrintCapsReport(client.DevicePath().c_str(), caps);
    WriteOutStr("<<<NUDDC_SNAPSHOT_STATS>>>\n");
    PrintStatsSnapshot(stats, false, hasAsioInfo ? &asioInfo : nullptr);
    WriteOutStr("<<<NUDDC_SNAPSHOT_DIAG>>>\n");
    (void)PrintDiagReport(
        deviceIndex, caps, stats,
        leaseProbeOk, leaseProbeWinErr, leaseProbeErr,
        hasAsioInfo, asioInfo, asioInfoWinErr, asioInfoErr);
    WriteOutStr("<<<NUDDC_SNAPSHOT_END>>>\n");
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
                WriteErrLine("[ERR] ", "--device requires a non-negative integer index.");
                return 1;
            }
            argIdx += 2;
        } else if (Eq(arg, "-h") || Eq(arg, "--help") || Eq(arg, "help")) {
            PrintUsage();
            return 0;
        } else if (Eq(arg, "-V") || Eq(arg, "--version") || Eq(arg, "version")) {
            StackBuf<96> sb;
            sb.PutStr("nuddc-ctl v").PutStr(kCtlVersionStr)
              .PutStr(" (ABI v1.0 0x").PutHex(static_cast<uint64_t>(NUDDC_ABI_VERSION), true, 8U).PutStr(")\n");
            WriteOut(sb);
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
            WriteErrLine("[ERR] Unexpected argument for 'caps': ", subArgv[0]);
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
            WriteErrLine("[ERR] Unexpected argument for 'diag': ", subArgv[0]);
            return 1;
        }
        return CmdDiag(deviceIndex);
    }
    if (Eq(cmd, "snapshot")) {
        if (subArgc > 0) {
            WriteErrLine("[ERR] Unexpected argument for 'snapshot': ", subArgv[0]);
            return 1;
        }
        return CmdSnapshot(deviceIndex);
    }

    {
        static constexpr char kUnkPrefix[] = "[ERR] Unknown command '";
        static constexpr char kUnkSuffix[] = "'. Run 'nuddc-ctl --help'.\n";
        (void)std::fwrite(kUnkPrefix, 1U, sizeof(kUnkPrefix) - 1U, stderr);
        if (cmd != nullptr && cmd[0] != '\0') {
            (void)std::fwrite(cmd, 1U, std::strlen(cmd), stderr);
        }
        (void)std::fwrite(kUnkSuffix, 1U, sizeof(kUnkSuffix) - 1U, stderr);
    }
    return 1;
}
