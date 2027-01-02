/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <windows.h>

#include <atomic>
#include <cstddef>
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

/* Lightweight, bounds-checked, zero-vsnprintf, always-NUL-terminated string builder. */
class StrBuf {
public:
    StrBuf(char* buf, size_t cap) noexcept;

    StrBuf(const StrBuf&) = delete;
    StrBuf& operator=(const StrBuf&) = delete;

    void        Reset() noexcept;
    const char* Data() const noexcept { return (buf_ != nullptr) ? buf_ : ""; }
    const char* CStr() const noexcept { return Data(); }
    size_t      Size() const noexcept { return len_; }
    size_t      Capacity() const noexcept { return cap_; }
    bool        Empty() const noexcept { return len_ == 0U; }
    bool        Truncated() const noexcept { return truncated_; }

    StrBuf& PutChar(char c) noexcept;
    StrBuf& PutStr(const char* s) noexcept;
    StrBuf& PutStrLen(const char* s, size_t n) noexcept;
    StrBuf& PutU64(uint64_t val) noexcept;
    StrBuf& PutU32(uint32_t val) noexcept { return PutU64(static_cast<uint64_t>(val)); }
    StrBuf& PutI64(int64_t val) noexcept;
    StrBuf& PutI32(int32_t val) noexcept { return PutI64(static_cast<int64_t>(val)); }
    StrBuf& PutHex(uint64_t val, bool uppercase = false, uint32_t minWidth = 0U) noexcept;
    StrBuf& PutFixed(double val, uint32_t fracDigits) noexcept;
    StrBuf& PutFixedX100(uint32_t valX100) noexcept;

    std::string ToString() const;

protected:
    StrBuf() noexcept : buf_(nullptr), cap_(0U), len_(0U), truncated_(false) {}
    void Init(char* buf, size_t cap) noexcept;

    char*  buf_;
    size_t cap_;
    size_t len_;
    bool   truncated_;
};

template <size_t N>
class StackBuf final : public StrBuf {
    static_assert(N >= 1U, "StackBuf capacity must be at least 1 byte");
public:
    StackBuf() noexcept : StrBuf() {
        Init(storage_, N);
    }

    StackBuf(const StackBuf&) = delete;
    StackBuf& operator=(const StackBuf&) = delete;

private:
    char storage_[N];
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
    bool DeviceIoControlChecked(DWORD ioctlCode,
                                const char* ioctlName,
                                const void* inBuf,
                                DWORD inSize,
                                void* outBuf,
                                DWORD outSize,
                                std::string& outError) const;

    HANDLE handle_ = INVALID_HANDLE_VALUE;
    std::string devicePath_;
    mutable DWORD lastWin32Error_ = ERROR_SUCCESS;
};

/* Shared string & numeric parsing helpers (used by ctl_core, main.cpp, and tests). */
std::string WideToUtf8(const wchar_t* wide);
std::string WideToUtf8(const std::wstring& wide);
bool        ContainsAsciiCaseInsensitive(const wchar_t* haystack, const wchar_t* needle) noexcept;
bool        ParseUint32Strict(const char* text, uint32_t& outVal) noexcept;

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
void        FormatBufferSettingTo(StrBuf& out, bool exists, uint32_t frames) noexcept;
std::string FormatBufferSetting(bool exists, uint32_t frames);
uint32_t    ResolvePreferredBufferFramesForRate(uint32_t prefFrames, uint32_t sampleRateHz);
uint32_t    ComputeCompactAsioRingCapForCtl(uint32_t sampleRateHz, uint32_t asioBufFrames, uint32_t batchMult);
uint32_t    ComputeEffectiveAsioBatchMultiplier(uint32_t asioBufferFrames,
                                                uint32_t activeUrbMs,
                                                uint32_t sampleRateHz,
                                                uint32_t ringCapacityFrames,
                                                uint32_t activeQueueCount,
                                                uint32_t requestedBatch);
void        FormatAsioBatchSummaryTo(StrBuf& out,
                                     const NUDDC_TUNING_PARAMS& tuning,
                                     uint32_t sampleRateHz,
                                     bool hasPrefBuf,
                                     uint32_t prefBufFrames) noexcept;
std::string FormatAsioBatchSummary(const NUDDC_TUNING_PARAMS& tuning,
                                   uint32_t sampleRateHz,
                                   bool hasPrefBuf,
                                   uint32_t prefBufFrames);
void        FormatAsioBatchSummaryLiveTo(StrBuf& out,
                                         const NUDDC_TUNING_PARAMS& tuning,
                                         uint32_t sampleRateHz,
                                         uint32_t activeBufFrames,
                                         uint32_t activeRingCap) noexcept;
std::string FormatAsioBatchSummaryLive(const NUDDC_TUNING_PARAMS& tuning,
                                       uint32_t sampleRateHz,
                                       uint32_t activeBufFrames,
                                       uint32_t activeRingCap);
void        FormatClampedFlagsTo(StrBuf& out, uint32_t flags) noexcept;
std::string ClampedFlagsToString(uint32_t flags);
void        FormatContiguousDmaFlagsTo(StrBuf& out, uint32_t flags) noexcept;
std::string ContiguousDmaFlagsToString(uint32_t flags);
void        FormatExtFlagsTo(StrBuf& out, uint16_t extFlags) noexcept;
std::string ExtFlagsToString(uint16_t extFlags);
void        FormatSupportedRatesTo(StrBuf& out, uint32_t mask) noexcept;
std::string SupportedRatesToString(uint32_t mask);
double Fixed16_16ToDouble(uint32_t val);
double Fixed32_32ToDouble(uint64_t val);
double PpmFromNominal(double samplesPerUframe, uint32_t sampleRateHz) noexcept;
/* Formats "(<ppm> ppm)" when sampleRateHz > 0 and samplesPerUframe > 0, else "(N/A)". */
void        FormatPpmTagTo(StrBuf& out, double samplesPerUframe, uint32_t sampleRateHz) noexcept;
std::string FormatPpmTag(double samplesPerUframe, uint32_t sampleRateHz);

/* Single-source-of-truth dynamic usage block buffer capacity & formatter (tested for 0 truncation). */
inline constexpr size_t kUsageDynamicBlockBufCap = 384U;
void        FormatUsageDynamicBlockTo(StrBuf& out) noexcept;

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

enum class TuningClampsDiagStatus {
    None,
    ExpectedWaveRtClamp,
    ExpectedHighRateClamp,
    ExpectedFeatureClamp,
    UnexpectedWarn
};

struct TuningClampsDiagResult {
    TuningClampsDiagStatus status = TuningClampsDiagStatus::None;
    bool                   isOk   = false;
    bool                   isInfo = false;
    bool                   isWarn = false;
    std::string            message;
};

TuningClampsDiagResult ClassifyTuningClampsDiag(uint32_t streamOwner,
                                                uint32_t streamState,
                                                uint32_t sampleRateHz,
                                                const NUDDC_TUNING_PARAMS& tuning);

/* CU-T1-2: Live ASIO CPU & OS4-1 CPU topology diagnostics with dynamic generic xHCI DPC core. */
enum class AsioCpuDiagSeverity {
    Ok,
    Info,
    Warn
};

AsioCpuDiagSeverity ClassifyLiveAsioCpuDiag(bool streamRunning,
                                            bool activeOwner,
                                            uint32_t activeCpu,
                                            uint32_t targetCpu,
                                            uint32_t expectedDpcCore = 1U,
                                            uint32_t logicalCpuCount = 0U) noexcept;

bool TryResolvePinnedSingleCpuFromMask(uint64_t affinityMask,
                                       uint32_t& outCpuIndex) noexcept;

struct CpuTopologySnapshot {
    bool                  cpuSetQueryOk    = false;
    bool                  cacheQueryOk     = false;
    bool                  affinityOk       = false;
    bool                  isHybrid         = false;
    uint32_t              logicalCpuCount  = 0U;   /* Group 0 logical CPU count */
    uint64_t              pCoreMask        = 0ULL; /* Highest EfficiencyClass CPUs (or all CPUs if uniform) */
    uint64_t              eCoreMask        = 0ULL; /* Lower EfficiencyClass CPUs (0 if uniform) */
    uint64_t              parkedMask       = 0ULL; /* Group 0 CPUs with CpuSet.Parked == 1 */
    uint64_t              procAffinityMask = 0ULL; /* GetProcessAffinityMask process mask */
    uint64_t              sysAffinityMask  = 0ULL; /* GetProcessAffinityMask system mask */
    std::vector<uint64_t> eCoreL2Clusters;         /* Sorted unique Group 0 L2 masks overlapping eCoreMask */
    uint32_t              totalL2Clusters  = 0U;   /* Count of unique Group 0 L2 cache masks */
};

enum class CpuTopologyDiagStatus {
    Healthy,
    CliShellMaskExcluded,
    TargetExcludedByProcMask,
    TargetUnavailableInSystem,
    TargetParked,
    TargetOnECore,
    TargetCollidesOsOrXhci
};

struct CpuTopologyDiagResult {
    CpuTopologyDiagStatus status = CpuTopologyDiagStatus::Healthy;
    bool                  isWarn = false;
    bool                  isInfo = false;
    std::string           summary;
};

CpuTopologySnapshot QueryCpuTopologySnapshot();
CpuTopologyDiagResult EvaluateCpuTopologyDiag(const CpuTopologySnapshot& topo,
                                              uint32_t targetAsioCpu,
                                              bool hasLiveAsioCpu = false,
                                              uint32_t liveAsioCpu = 0U,
                                              bool procMaskIsAsioHost = false,
                                              uint32_t expectedDpcCore = 1U);

/* [S-1 / RT6-1] QueryDosDeviceW zero-DLL discovery & CfgMgr32 Multi-SZ safety helpers. */
inline constexpr ULONG    kCmMaxListChars   = 1048576UL; /* 1M UTF-16 code units = 2 MiB */
inline constexpr uint32_t kCmListMaxRetries = 4U;
inline constexpr wchar_t  kNuddcDosDeviceGuidSuffix[] = L"#{6e3d7a41-9b12-4f8c-a310-20b130660001}";
inline constexpr wchar_t  kNuddcPriorityVidPid[]      = L"VID_20B1&PID_3066";

inline constexpr bool IsNuddcAccessConflictError(DWORD err) noexcept {
    return (err == ERROR_SHARING_VIOLATION) ||
           (err == ERROR_BUSY) ||
           (err == ERROR_ACCESS_DENIED);
}

bool InsertSortedUniqueU64(uint64_t* arr, size_t& count, size_t cap, uint64_t val) noexcept;
bool ContainsAsciiCaseInsensitiveLen(const wchar_t* haystack,
                                     size_t haystackLen,
                                     const wchar_t* needle) noexcept;
bool SelectNuddcDosDeviceFromQueryBufferW(const wchar_t* dosBuf,
                                          size_t writtenChars,
                                          size_t bufCap,
                                          uint32_t targetIndex,
                                          std::wstring& outPath);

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
