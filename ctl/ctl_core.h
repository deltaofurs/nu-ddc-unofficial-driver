/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "nuddc_abi.h"

namespace nuddc {

/* Global cooperative Ctrl+C / close cancellation state (used by `stats --watch`). */
extern std::atomic<bool> g_cancelRequested;

void   SignalCancelRequested() noexcept;
HANDLE GetCancelEventHandle() noexcept;
void   ResetCancelStateForTest() noexcept;
void   EnterCleanupGuard() noexcept;
void   LeaveCleanupGuard() noexcept;
void   WaitForCleanupGuard(DWORD timeoutMs) noexcept;

struct CleanupScopeGuard final {
    CleanupScopeGuard() noexcept { EnterCleanupGuard(); }
    ~CleanupScopeGuard() noexcept { LeaveCleanupGuard(); }
    CleanupScopeGuard(const CleanupScopeGuard&) = delete;
    CleanupScopeGuard& operator=(const CleanupScopeGuard&) = delete;
};

/* Lightweight Win32 CfgMgr32 + DeviceIoControl client for concurrent CLI control. */
class NuddcClient {
public:
    NuddcClient() = default;
    ~NuddcClient();

    NuddcClient(const NuddcClient&) = delete;
    NuddcClient& operator=(const NuddcClient&) = delete;

    /* Enumerates GUID_DEVINTERFACE_NUDDC and opens a shared control handle. */
    bool Open(uint32_t deviceIndex, bool writeAccess, std::string& outError);
    void Close();
    bool IsOpen() const { return handle_ != INVALID_HANDLE_VALUE; }
    const std::string& DevicePath() const { return devicePath_; }
    DWORD LastWin32Error() const noexcept { return lastWin32Error_; }
    bool  LastErrorWasDisconnect() const noexcept;

    bool GetCaps(NUDDC_CAPS_OUT& outCaps, std::string& outError) const;
    bool GetStats(bool resetInterval, NUDDC_STATS_OUT& outStats, std::string& outError) const;
    bool SetTuningLive(const NUDDC_TUNING_PARAMS& requested,
                       NUDDC_TUNING_PARAMS& outEffective,
                       std::string& outError) const;
    bool SetTelemetryLease(bool enable, std::string& outError) const;
    bool GetAsioInfo(NUDDC_ASIO_INFO_OUT& outInfo, std::string& outError) const;

    static std::string FormatWin32Error(DWORD err);
    static bool IsDeviceDisconnectError(DWORD err) noexcept;

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    std::string devicePath_;
    mutable DWORD lastWin32Error_ = ERROR_SUCCESS;
};

/* Human-readable enum / fixed-point formatting helpers. */
const char* StreamStateToString(uint32_t state);
const char* StreamOwnerToString(uint32_t owner);
const char* FormatTagToString(uint32_t formatTag);
const char* PacingModeToString(uint32_t mode);
const char* StartModeToString(uint32_t mode);
const char* FbFilterModeToString(uint32_t mode);
const char* SimdModeToString(uint32_t mode);
const char* AsioBatchCodeToString(uint32_t batchCode);
const char* TelemetryModeToString(uint32_t mode);
bool        IsValidPreferredBufferFrames(uint32_t frames);
bool        ParseBufferFramesArg(const char* val, uint32_t& outFrames, std::string& outError);
std::string FormatBufferSetting(bool exists, uint32_t frames);
uint32_t    ResolvePreferredBufferFramesForRate(uint32_t prefFrames, uint32_t sampleRateHz);
uint32_t    ComputeCompactAsioRingCapForCtl(uint32_t sampleRateHz, uint32_t asioBufFrames, uint32_t batchMult);
uint32_t    ComputeEffectiveAsioBatchMultiplier(uint32_t asioBufferFrames,
                                                uint32_t activeUrbMs,
                                                uint32_t sampleRateHz,
                                                uint32_t ringCapacityFrames,
                                                uint32_t activeQueueCount,
                                                uint32_t requestedBatch);
std::string FormatAsioBatchSummary(const NUDDC_TUNING_PARAMS& tuning,
                                   uint32_t sampleRateHz,
                                   bool hasPrefBuf,
                                   uint32_t prefBufFrames);
std::string FormatAsioBatchSummaryLive(const NUDDC_TUNING_PARAMS& tuning,
                                       uint32_t sampleRateHz,
                                       uint32_t activeBufFrames,
                                       uint32_t activeRingCap);
std::string ClampedFlagsToString(uint32_t flags);
std::string ContiguousDmaFlagsToString(uint32_t flags);
std::string ExtFlagsToString(uint16_t extFlags);
std::string SupportedRatesToString(uint32_t mask);
double Fixed16_16ToDouble(uint32_t val);
double Fixed32_32ToDouble(uint64_t val);
/* Formats "(<ppm> ppm)" when sampleRateHz > 0 and samplesPerUframe > 0, else "(N/A)". */
std::string FormatPpmTag(double samplesPerUframe, uint32_t sampleRateHz);

/* Production CLI `stats` argument parser (shared by main.cpp and unit tests). */
bool ParseStatsArgs(int argc,
                    const char* const* argv,
                    bool& outWatch,
                    uint32_t& outWatchMs,
                    bool& outReset,
                    std::string& outError);

/* Production CLI `tune` argument parser (shared by main.cpp and unit tests). */
bool ParseTuneArgs(int argc,
                   const char* const* argv,
                   NUDDC_TUNING_PARAMS& inOutParams,
                   bool& outModified,
                   bool& outTouchedAsioOnly,
                   std::string& outError);

/* Tuning presets for `preset` command. */
enum class TuningPreset {
    UltraQuiet,
    Balanced,
    LowLatency,
    Compat
};

bool ParseTuningPreset(const std::string& text, TuningPreset& outPreset);
/* Production CLI `preset` argument parser (shared by main.cpp and unit tests). */
bool ParsePresetArgs(int argc,
                     const char* const* argv,
                     TuningPreset& outPreset,
                     bool& outSaveBuffer,
                     bool& outKeepTelemetry,
                     std::string& outError);
const char* TuningPresetToString(TuningPreset preset);
void BuildPresetTuning(TuningPreset preset, uint32_t sampleRateHz, NUDDC_TUNING_PARAMS& outParams);
/* Builds a live preset request while preserving existing TargetAsioCpuIndex (and optional TelemetryMode). */
void BuildLivePresetRequest(TuningPreset preset,
                            uint32_t sampleRateHz,
                            const NUDDC_TUNING_PARAMS& currentTuning,
                            bool keepTelemetry,
                            NUDDC_TUNING_PARAMS& outParams);
uint32_t PresetRecommendedBufferFrames(TuningPreset preset); /* 0 = auto (1024/2048/4096) */
const char* PresetRecommendedBufferLabel(TuningPreset preset);

/* Returns max valid logical CPU index in Group 0 (0 .. min(cpuCount, 64) - 1). */
uint32_t GetMaxAsioCpuIndex();

/* Diagnostic validation & classification helpers (shared by CmdDiag and unit tests). */
enum class KernelIoctlProbeStatus {
    BothActive,
    LegacyPreV21,
    OnlyLeaseActive,
    LeaseProbeErrorOnly,
    BothFailed
};

struct KernelIoctlProbeResult {
    KernelIoctlProbeStatus status = KernelIoctlProbeStatus::BothFailed;
    bool                   ok     = false;
    std::string            message;
};

KernelIoctlProbeResult ClassifyKernelIoctlProbes(bool leaseProbeOk,
                                                 DWORD leaseProbeWinErr,
                                                 const std::string& leaseProbeErr,
                                                 bool hasAsioInfo,
                                                 DWORD asioInfoWinErr = ERROR_SUCCESS,
                                                 const std::string& asioInfoErr = std::string());

enum class TelemetryModeDiagStatus {
    SilentOrLeased,
    IntentionalCompatPreset,
    UnexpectedLatchedFull
};

struct TelemetryModeDiagResult {
    TelemetryModeDiagStatus status = TelemetryModeDiagStatus::SilentOrLeased;
    bool                    isWarn = false;
    bool                    isInfo = false;
    std::string             message;
};

bool IsCompatPresetTuning(const NUDDC_TUNING_PARAMS& tuning) noexcept;
TelemetryModeDiagResult ClassifyTelemetryModeDiag(const NUDDC_TUNING_PARAMS& tuning);

/* [S-1] CfgMgr32 Multi-SZ / USB Device-ID list safety limits & pure parsers. */
inline constexpr ULONG    kCmMaxListChars   = 1048576UL; /* 1M UTF-16 code units = 2 MiB */
inline constexpr uint32_t kCmListMaxRetries = 4U;

bool IsCmListSizeValid(ULONG listChars) noexcept;
bool ParseMultiSzListW(const wchar_t* multiSz,
                       size_t bufferChars,
                       std::vector<std::wstring>& outEntries);
bool SelectMultiSzEntryW(const wchar_t* multiSz,
                         size_t bufferChars,
                         uint32_t targetIndex,
                         std::wstring& outEntry);
bool IsNuDdcParentUsbDeviceIdW(const std::wstring& deviceId) noexcept;
bool CollectNuDdcParentUsbDeviceIdsW(const wchar_t* multiSz,
                                     size_t bufferChars,
                                     std::vector<std::wstring>& outDeviceIds);
std::string FormatMissingInterfaceDiagnosis(uint32_t deviceIndex,
                                            bool foundPresentUsbDevice,
                                            const std::string& serviceName);
bool EnumeratePresentUsbDeviceIdsW(std::vector<wchar_t>& outMultiSz, ULONG& outChars);

}  // namespace nuddc
