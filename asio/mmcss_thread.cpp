// SPDX-License-Identifier: GPL-3.0-only
// WATERFALL NU-DDC Minimal ASIO 2.2 Driver
// Pro Audio MMCSS real-time worker thread implementation.
// NOTE: Strictly avoids timeBeginPeriod(); relies solely on kernel NotifyEvent + MMCSS.

#include "mmcss_thread.h"

#include <avrt.h>

#include <algorithm>
#include <cstring>

namespace nuddc::asio {

#if defined(_MSC_VER) && !defined(_DEBUG)
// Optimize cold setup/teardown/page-pinning paths for size so VirtualLock'd DLL .text
// spans minimum physical pages; hot RT functions explicitly switch to optimize("t", on).
#pragma optimize("t", off)
#pragma optimize("s", on)
#endif

namespace {

using FnGetSystemCpuSetInformation = BOOL(WINAPI*)(
    PSYSTEM_CPU_SET_INFORMATION Information,
    ULONG BufferLength,
    PULONG ReturnedLength,
    HANDLE Process,
    ULONG Flags);

using FnSetThreadSelectedCpuSets = BOOL(WINAPI*)(
    HANDLE Thread,
    const ULONG* CpuSetIds,
    ULONG CpuSetIdCount);

// Local binary-identical definition of Windows 10 1709+ THREAD_POWER_THROTTLING_STATE
// so both x64 and x86 (regardless of NTDDI_VERSION) compile cleanly with zero warnings.
struct NuddcThreadPowerThrottlingState {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
};

constexpr DWORD kNuddcThreadInfoClassPowerThrottling  = 3U; // ThreadPowerThrottling
constexpr ULONG kNuddcThreadPowerThrottlingCurVersion = 1U; // THREAD_POWER_THROTTLING_CURRENT_VERSION
constexpr ULONG kNuddcThreadPowerThrottlingExecSpeed  = 1U; // THREAD_POWER_THROTTLING_EXECUTION_SPEED

#ifdef THREAD_POWER_THROTTLING_CURRENT_VERSION
static_assert(sizeof(NuddcThreadPowerThrottlingState) == sizeof(THREAD_POWER_THROTTLING_STATE),
              "THREAD_POWER_THROTTLING_STATE size mismatch");
static_assert(kNuddcThreadPowerThrottlingCurVersion == THREAD_POWER_THROTTLING_CURRENT_VERSION,
              "THREAD_POWER_THROTTLING_CURRENT_VERSION mismatch");
static_assert(kNuddcThreadPowerThrottlingExecSpeed == THREAD_POWER_THROTTLING_EXECUTION_SPEED,
              "THREAD_POWER_THROTTLING_EXECUTION_SPEED mismatch");
#endif

// Local binary-identical definition of Windows 8+ MEMORY_PRIORITY_INFORMATION
// so both x64 and x86 (regardless of NTDDI_VERSION) compile cleanly with zero warnings.
struct NuddcMemoryPriorityInfo {
    ULONG MemoryPriority;
};

constexpr DWORD kNuddcThreadInfoClassMemoryPriority = 0U; // ThreadMemoryPriority
constexpr ULONG kNuddcMemoryPriorityNormal          = 5U; // MEMORY_PRIORITY_NORMAL

#ifdef MEMORY_PRIORITY_NORMAL
static_assert(sizeof(NuddcMemoryPriorityInfo) == sizeof(MEMORY_PRIORITY_INFORMATION),
              "MEMORY_PRIORITY_INFORMATION size mismatch");
static_assert(kNuddcMemoryPriorityNormal == static_cast<ULONG>(MEMORY_PRIORITY_NORMAL),
              "MEMORY_PRIORITY_NORMAL mismatch");
#endif

using FnSetThreadInformation = BOOL(WINAPI*)(
    HANDLE Thread,
    DWORD ThreadInformationClass,
    LPVOID ThreadInformation,
    DWORD ThreadInformationSize);

// Local binary-identical definition of Windows 10 1709+ PROCESS_POWER_THROTTLING_STATE
// so both x64 and x86 (regardless of NTDDI_VERSION) compile cleanly with zero warnings.
struct NuddcProcessPowerThrottlingState {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
};

constexpr DWORD kNuddcProcessInfoClassMemoryPriority   = 0U; // ProcessMemoryPriority
constexpr DWORD kNuddcProcessInfoClassPowerThrottling  = 4U; // ProcessPowerThrottling
constexpr ULONG kNuddcProcessPowerThrottlingCurVersion = 1U; // PROCESS_POWER_THROTTLING_CURRENT_VERSION
constexpr ULONG kNuddcProcessPowerThrottlingExecSpeed  = 1U; // PROCESS_POWER_THROTTLING_EXECUTION_SPEED

#ifdef PROCESS_POWER_THROTTLING_CURRENT_VERSION
static_assert(sizeof(NuddcProcessPowerThrottlingState) == sizeof(PROCESS_POWER_THROTTLING_STATE),
              "PROCESS_POWER_THROTTLING_STATE size mismatch");
static_assert(kNuddcProcessPowerThrottlingCurVersion == PROCESS_POWER_THROTTLING_CURRENT_VERSION,
              "PROCESS_POWER_THROTTLING_CURRENT_VERSION mismatch");
static_assert(kNuddcProcessPowerThrottlingExecSpeed == PROCESS_POWER_THROTTLING_EXECUTION_SPEED,
              "PROCESS_POWER_THROTTLING_EXECUTION_SPEED mismatch");
#endif

using FnGetProcessInformation = BOOL(WINAPI*)(
    HANDLE Process,
    DWORD ProcessInformationClass,
    LPVOID ProcessInformation,
    DWORD ProcessInformationSize);

using FnSetProcessInformation = BOOL(WINAPI*)(
    HANDLE Process,
    DWORD ProcessInformationClass,
    LPVOID ProcessInformation,
    DWORD ProcessInformationSize);

// Lock-free atomic Kernel32 dynamic proc cache (0 MSVC magic-static _Init_thread_*
// guards and 0 SleepConditionVariableSRW / WakeAllConditionVariable imports).
constexpr uintptr_t kKernel32ProcNotFound = static_cast<uintptr_t>(1U);

std::atomic<uintptr_t> g_kernel32Module{0U};
std::atomic<uintptr_t> g_pfnGetProcessInformation{0U};
std::atomic<uintptr_t> g_pfnSetProcessInformation{0U};
std::atomic<uintptr_t> g_pfnPrefetchVirtualMemory{0U};
std::atomic<uintptr_t> g_pfnGetProcessWorkingSetSizeEx{0U};
std::atomic<uintptr_t> g_pfnSetProcessWorkingSetSizeEx{0U};
std::atomic<uintptr_t> g_pfnSetThreadInformation{0U};
std::atomic<uintptr_t> g_pfnSetThreadSelectedCpuSets{0U};
std::atomic<uintptr_t> g_pfnGetSystemCpuSetInformation{0U};
std::atomic<uintptr_t> g_pfnGetProcessDefaultCpuSets{0U};
std::atomic<uint64_t>  g_cachedQpcFreqHz{0ULL};

__declspec(noinline) FARPROC ResolveKernel32Proc(std::atomic<uintptr_t>& cache,
                                                 const char* procName) noexcept
{
    uintptr_t raw = cache.load(std::memory_order_acquire);
    if (raw == 0U) {
        uintptr_t modRaw = g_kernel32Module.load(std::memory_order_acquire);
        if (modRaw == 0U) {
            const HMODULE hMod = GetModuleHandleW(L"kernel32.dll");
            modRaw = (hMod != nullptr)
                ? reinterpret_cast<uintptr_t>(hMod)
                : kKernel32ProcNotFound;
            g_kernel32Module.store(modRaw, std::memory_order_release);
        }
        FARPROC fn = nullptr;
        if (modRaw != kKernel32ProcNotFound) {
            fn = GetProcAddress(reinterpret_cast<HMODULE>(modRaw), procName);
        }
        raw = (fn != nullptr)
            ? reinterpret_cast<uintptr_t>(fn)
            : kKernel32ProcNotFound;
        cache.store(raw, std::memory_order_release);
    }
    return (raw == kKernel32ProcNotFound)
        ? nullptr
        : reinterpret_cast<FARPROC>(raw);
}

FnGetProcessInformation ResolveGetProcessInformation() noexcept
{
    return reinterpret_cast<FnGetProcessInformation>(
        ResolveKernel32Proc(g_pfnGetProcessInformation, "GetProcessInformation"));
}

FnSetProcessInformation ResolveSetProcessInformation() noexcept
{
    return reinterpret_cast<FnSetProcessInformation>(
        ResolveKernel32Proc(g_pfnSetProcessInformation, "SetProcessInformation"));
}

// Local binary-identical definition of Windows 8+ WIN32_MEMORY_RANGE_ENTRY and
// QUOTA_LIMITS_HARDWS_* flags so both x64 and x86 compile cleanly with zero new imports.
struct NuddcMemoryRangeEntry {
    PVOID  VirtualAddress;
    SIZE_T NumberOfBytes;
};

constexpr DWORD kNuddcQuotaHardWsMinEnable  = 0x00000001UL; // QUOTA_LIMITS_HARDWS_MIN_ENABLE
constexpr DWORD kNuddcQuotaHardWsMinDisable = 0x00000002UL; // QUOTA_LIMITS_HARDWS_MIN_DISABLE

#ifdef QUOTA_LIMITS_HARDWS_MIN_ENABLE
static_assert(kNuddcQuotaHardWsMinEnable == QUOTA_LIMITS_HARDWS_MIN_ENABLE,
              "QUOTA_LIMITS_HARDWS_MIN_ENABLE mismatch");
static_assert(kNuddcQuotaHardWsMinDisable == QUOTA_LIMITS_HARDWS_MIN_DISABLE,
              "QUOTA_LIMITS_HARDWS_MIN_DISABLE mismatch");
#endif
#if defined(_WIN32_WINNT) && (_WIN32_WINNT >= 0x0602)
static_assert(sizeof(NuddcMemoryRangeEntry) == sizeof(WIN32_MEMORY_RANGE_ENTRY),
              "WIN32_MEMORY_RANGE_ENTRY size mismatch");
#endif

using FnPrefetchVirtualMemory = BOOL(WINAPI*)(
    HANDLE hProcess,
    ULONG_PTR NumberOfEntries,
    NuddcMemoryRangeEntry* VirtualAddresses,
    ULONG Flags);

using FnGetProcessWorkingSetSizeEx = BOOL(WINAPI*)(
    HANDLE hProcess,
    PSIZE_T lpMinimumWorkingSetSize,
    PSIZE_T lpMaximumWorkingSetSize,
    PDWORD Flags);

using FnSetProcessWorkingSetSizeEx = BOOL(WINAPI*)(
    HANDLE hProcess,
    SIZE_T dwMinimumWorkingSetSize,
    SIZE_T dwMaximumWorkingSetSize,
    DWORD Flags);

FnPrefetchVirtualMemory ResolvePrefetchVirtualMemory() noexcept
{
    return reinterpret_cast<FnPrefetchVirtualMemory>(
        ResolveKernel32Proc(g_pfnPrefetchVirtualMemory, "PrefetchVirtualMemory"));
}

FnGetProcessWorkingSetSizeEx ResolveGetProcessWorkingSetSizeEx() noexcept
{
    return reinterpret_cast<FnGetProcessWorkingSetSizeEx>(
        ResolveKernel32Proc(g_pfnGetProcessWorkingSetSizeEx, "GetProcessWorkingSetSizeEx"));
}

FnSetProcessWorkingSetSizeEx ResolveSetProcessWorkingSetSizeEx() noexcept
{
    return reinterpret_cast<FnSetProcessWorkingSetSizeEx>(
        ResolveKernel32Proc(g_pfnSetProcessWorkingSetSizeEx, "SetProcessWorkingSetSizeEx"));
}

void PreTouchReadOnlyPages(const void* base, size_t bytes) noexcept
{
    if (base == nullptr || bytes == 0U) {
        return;
    }
    const volatile uint8_t* p = static_cast<const volatile uint8_t*>(base);
    volatile uint8_t sink = 0U;
    for (size_t off = 0U; off < bytes; off += 4096U) {
        sink = p[off];
    }
    sink = p[bytes - 1U];
    (void)sink;
}

// Pre-touch 32 KB of committed worker stack pages (8 x 4 KB pages) once before
// entering the real-time loop so guard-page expansion and initial zero-page faults
// occur during startup instead of inside the first host bufferSwitch() callback.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 6262) // intentional 32 KiB stack probe to pre-touch committed stack pages
#endif
__declspec(noinline) void PreTouchWorkerStackPages() noexcept
{
    constexpr size_t kProbeBytes = 32U * 1024U;
    volatile uint8_t stackProbe[kProbeBytes];
    for (size_t off = 0U; off < kProbeBytes; off += 4096U) {
        stackProbe[off] = 0U;
    }
    stackProbe[kProbeBytes - 1U] = 0U;
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

// RAII wrapper guaranteeing symmetric PlaybackProcessQosManager::Acquire()/Release()
// across every RunLoop() exit path (normal stop, re-entrant stop, kernel abort).
class ScopedPlaybackProcessQos final {
public:
    explicit ScopedPlaybackProcessQos(PlaybackProcessQosManager& mgr) noexcept
        : m_mgr(mgr)
        , m_active(true)
    {
        m_mgr.Acquire();
    }

    ~ScopedPlaybackProcessQos() noexcept
    {
        ReleaseNow();
    }

    void ReleaseNow() noexcept
    {
        if (m_active) {
            m_active = false;
            m_mgr.Release();
        }
    }

    ScopedPlaybackProcessQos(const ScopedPlaybackProcessQos&) = delete;
    ScopedPlaybackProcessQos& operator=(const ScopedPlaybackProcessQos&) = delete;

private:
    PlaybackProcessQosManager& m_mgr;
    bool                       m_active;
};

// Initial stack commit for CreateThread (64 KB, WITHOUT STACK_SIZE_PARAM_IS_A_RESERVATION
// so the host process's default 1 MB reservation is fully preserved for heavy callbacks).
constexpr SIZE_T kWorkerStackPreCommitBytes = static_cast<SIZE_T>(64U) * 1024U;

RefcountedCodePin         g_dllCodePin;
PlaybackProcessQosManager g_playbackProcessQos;

NUDDC_NOINLINE void DisableThreadPowerThrottling(HANDLE thread) noexcept
{
    const auto pSetThreadInfo = reinterpret_cast<FnSetThreadInformation>(
        ResolveKernel32Proc(g_pfnSetThreadInformation, "SetThreadInformation"));
    if (pSetThreadInfo == nullptr) {
        return;
    }

    NuddcThreadPowerThrottlingState state{};
    state.Version     = kNuddcThreadPowerThrottlingCurVersion;
    state.ControlMask = kNuddcThreadPowerThrottlingExecSpeed;
    state.StateMask   = 0U; // HighQoS: explicitly disable EcoQoS / E-Core demotion
    (void)pSetThreadInfo(thread,
                         kNuddcThreadInfoClassPowerThrottling,
                         &state,
                         static_cast<DWORD>(sizeof(state)));

    // Pin worker thread memory priority to MEMORY_PRIORITY_NORMAL (5) so Windows
    // background/minimized host demotion cannot aggressively trim RT worker pages.
    NuddcMemoryPriorityInfo memPrio{};
    memPrio.MemoryPriority = kNuddcMemoryPriorityNormal;
    (void)pSetThreadInfo(thread,
                         kNuddcThreadInfoClassMemoryPriority,
                         &memPrio,
                         static_cast<DWORD>(sizeof(memPrio)));
}

bool TryClearCpuSets(HANDLE thread) noexcept
{
    const auto pSetThreadCpuSets = reinterpret_cast<FnSetThreadSelectedCpuSets>(
        ResolveKernel32Proc(g_pfnSetThreadSelectedCpuSets, "SetThreadSelectedCpuSets"));
    if (pSetThreadCpuSets == nullptr) {
        return false;
    }
    return pSetThreadCpuSets(thread, nullptr, 0U) != FALSE;
}

NUDDC_NOINLINE uint32_t QueryLogicalProcessorCountGroup0() noexcept
{
    const DWORD active = GetActiveProcessorCount(0);
    if (active > 0) {
        return static_cast<uint32_t>(active);
    }
    SYSTEM_INFO sysInfo{};
    GetSystemInfo(&sysInfo);
    return (sysInfo.dwNumberOfProcessors > 0)
        ? static_cast<uint32_t>(sysInfo.dwNumberOfProcessors)
        : 1U;
}

__declspec(noinline) bool TryPinWithCpuSets(HANDLE thread, uint32_t targetLogicalCpu) noexcept
{
    const auto pGetCpuSets = reinterpret_cast<FnGetSystemCpuSetInformation>(
        ResolveKernel32Proc(g_pfnGetSystemCpuSetInformation, "GetSystemCpuSetInformation"));
    const auto pSetThreadCpuSets = reinterpret_cast<FnSetThreadSelectedCpuSets>(
        ResolveKernel32Proc(g_pfnSetThreadSelectedCpuSets, "SetThreadSelectedCpuSets"));

    if (pGetCpuSets == nullptr || pSetThreadCpuSets == nullptr) {
        return false;
    }

    // Fixed 4 KB stack buffer avoids heap allocation on the RT thread.
    alignas(8) uint8_t buf[4096];
    ULONG returnedLen = 0;
    if (pGetCpuSets(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf),
                    static_cast<ULONG>(sizeof(buf)),
                    &returnedLen,
                    GetCurrentProcess(),
                    0) == FALSE) {
        return false;
    }

    ULONG offset = 0;
    while (offset + sizeof(ULONG) * 2U <= returnedLen) {
        const auto* info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf + offset);
        if (info->Size == 0U || info->Size > returnedLen - offset) {
            break;
        }
        if (info->Type == CpuSetInformation &&
            info->CpuSet.Group == 0 &&
            static_cast<uint32_t>(info->CpuSet.LogicalProcessorIndex) == targetLogicalCpu) {
            const ULONG cpuSetId = info->CpuSet.Id;
            return pSetThreadCpuSets(thread, &cpuSetId, 1U) != FALSE;
        }
        offset += info->Size;
    }
    return false;
}

using FnGetProcessDefaultCpuSets = BOOL(WINAPI*)(
    HANDLE Process,
    PULONG CpuSetIds,
    ULONG CpuSetIdCount,
    PULONG RequiredIdCount);

// A-4: Cold query mapping the current process's Default CPU Sets (e.g. a dedicated-RT +
// control-core split host) into a Group 0 logical CPU bitmask. Returns 0 when unset or unavailable.
NUDDC_NOINLINE uint64_t QueryProcessDefaultCpuSetMaskGroup0() noexcept
{
    const FnGetProcessDefaultCpuSets pGetDefCpuSets = reinterpret_cast<FnGetProcessDefaultCpuSets>(
        ResolveKernel32Proc(g_pfnGetProcessDefaultCpuSets, "GetProcessDefaultCpuSets"));
    const FnGetSystemCpuSetInformation pGetSysCpuSets = reinterpret_cast<FnGetSystemCpuSetInformation>(
        ResolveKernel32Proc(g_pfnGetSystemCpuSetInformation, "GetSystemCpuSetInformation"));
    if (pGetDefCpuSets == nullptr || pGetSysCpuSets == nullptr) {
        return 0ULL;
    }

    ULONG defIds[64];
    ULONG defCount = 0U;
    if (pGetDefCpuSets(GetCurrentProcess(), defIds, 64U, &defCount) == FALSE ||
        defCount == 0U || defCount > 64U) {
        return 0ULL;
    }

    alignas(8) uint8_t stackBuf[4096];
    ULONG returnedLen = 0U;
    if (pGetSysCpuSets(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(stackBuf),
                       static_cast<ULONG>(sizeof(stackBuf)),
                       &returnedLen,
                       GetCurrentProcess(),
                       0) == FALSE) {
        return 0ULL;
    }
    if (returnedLen > static_cast<ULONG>(sizeof(stackBuf))) {
        returnedLen = static_cast<ULONG>(sizeof(stackBuf));
    }

    uint64_t mask = 0ULL;
    ULONG offset = 0U;
    while (offset + sizeof(ULONG) * 2U <= returnedLen) {
        const auto* info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(stackBuf + offset);
        if (info->Size == 0U || info->Size > returnedLen - offset) {
            break;
        }
        if (info->Size >= sizeof(SYSTEM_CPU_SET_INFORMATION) &&
            info->Type == CpuSetInformation &&
            info->CpuSet.Group == 0 &&
            info->CpuSet.LogicalProcessorIndex < 64) {
            const ULONG id = info->CpuSet.Id;
            for (ULONG i = 0U; i < defCount; ++i) {
                if (defIds[i] == id) {
                    mask |= (1ULL << static_cast<uint32_t>(info->CpuSet.LogicalProcessorIndex));
                    break;
                }
            }
        }
        offset += info->Size;
    }
    return mask;
}

// Computes floor((a * b) / denom) without 64-bit overflow, given a < denom and denom > 0.
NUDDC_NOINLINE uint64_t MulDivU64Exact(uint64_t a, uint64_t b, uint64_t denom) noexcept
{
    if (a == 0ULL || b == 0ULL) {
        return 0ULL;
    }
    if (a <= UINT64_MAX / b) {
        return (a * b) / denom;
    }
#if defined(_M_X64)
    uint64_t hi = 0ULL;
    const uint64_t lo = _umul128(a, b, &hi);
    uint64_t rem = 0ULL;
    return _udiv128(hi, lo, denom, &rem);
#else
    // Portable exact 64-bit shift-add modular multiply-divide (a < denom guarantees no overflow).
    uint64_t quotient  = 0ULL;
    uint64_t remainder = 0ULL;
    for (int bit = 63; bit >= 0; --bit) {
        quotient <<= 1;
        // Double remainder mod denom
        if (remainder >= denom - remainder) {
            remainder = remainder - (denom - remainder);
            quotient += 1ULL;
        } else {
            remainder <<= 1;
        }
        if (((b >> bit) & 1ULL) != 0ULL) {
            if (remainder >= denom - a) {
                remainder = remainder - (denom - a);
                quotient += 1ULL;
            } else {
                remainder += a;
            }
        }
    }
    return quotient;
#endif
}

#if !defined(NUDDC_ASIO_DLL_BUILD)
struct StandaloneAsioMessageContext {
    decltype(ASIOCallbacks::asioMessage) asioMessage;
    ASIOInt32                            selector;
    HMODULE                              hModSelf;
};

DWORD WINAPI StandaloneAsioMessageThreadProc(LPVOID param) noexcept
{
    auto* ctx = static_cast<StandaloneAsioMessageContext*>(param);
    if (ctx == nullptr) {
        return 0;
    }

    auto            asioMessage = ctx->asioMessage;
    const ASIOInt32 selector    = ctx->selector;
    HMODULE         hModSelf    = ctx->hModSelf;
    HeapFree(GetProcessHeap(), 0, ctx);

    if (asioMessage != nullptr) {
        (void)asioMessage(selector, 0, nullptr, nullptr);
    }

    if (hModSelf != nullptr) {
        FreeLibraryAndExitThread(hModSelf, 0);
    }
    return 0;
}

void LaunchStandaloneAsyncAsioMessage(decltype(ASIOCallbacks::asioMessage) asioMessage,
                                      ASIOInt32 selector) noexcept
{
    if (asioMessage == nullptr) {
        return;
    }

    HMODULE hModSelf = nullptr;
    (void)GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
        reinterpret_cast<LPCWSTR>(&StandaloneAsioMessageThreadProc),
        &hModSelf);

    auto* ctx = static_cast<StandaloneAsioMessageContext*>(
        HeapAlloc(GetProcessHeap(), 0, sizeof(StandaloneAsioMessageContext)));
    if (ctx == nullptr) {
        if (hModSelf != nullptr) {
            FreeLibrary(hModSelf);
        }
        return;
    }

    ctx->asioMessage = asioMessage;
    ctx->selector    = selector;
    ctx->hModSelf    = hModSelf;

    HANDLE hThread = CreateThread(nullptr, 0, &StandaloneAsioMessageThreadProc, ctx, 0, nullptr);
    if (hThread == nullptr) {
        HeapFree(GetProcessHeap(), 0, ctx);
        if (hModSelf != nullptr) {
            FreeLibrary(hModSelf);
        }
        return;
    }
    // Detached: never joined in Stop() -> zero AB-BA deadlock with host callbacks.
    CloseHandle(hThread);
}
#endif // !defined(NUDDC_ASIO_DLL_BUILD)

// Cold /Os non-10 MHz QPC -> ns arithmetic (modern Windows 10/11 invariant TSC uses 10 MHz fast path).
__declspec(noinline) uint64_t QpcTicksToNanosecondsSlowCold(uint64_t qpcTicks,
                                                            uint64_t qpcFrequencyHz) noexcept
{
    constexpr uint64_t kNsPerSec = 1000000000ULL;
    if (qpcFrequencyHz == 0ULL) {
        return 0ULL;
    }
    const uint64_t secs   = qpcTicks / qpcFrequencyHz;
    const uint64_t rem    = qpcTicks % qpcFrequencyHz;
    const uint64_t fracNs = MulDivU64Exact(rem, kNsPerSec, qpcFrequencyHz);
    if (secs > (UINT64_MAX / kNsPerSec)) {
        return UINT64_MAX;
    }
    const uint64_t secNs = secs * kNsPerSec;
    return (fracNs > UINT64_MAX - secNs) ? UINT64_MAX : (secNs + fracNs);
}

// Cold /Os exact 64-bit QPC sample extrapolation fallback (non-10 MHz QPC, rate > 1 MHz,
// or non-multiple-of-100 Hz rate; keeps ReadInterpolatedPosition free of 64-bit mul/div on x86).
__declspec(noinline) uint64_t ExtrapolateFramesNon10MHzCold(uint64_t elapsedTicks,
                                                            uint64_t qpcFreq,
                                                            uint32_t sampleRateHz) noexcept
{
    if (qpcFreq == 0ULL || sampleRateHz == 0U || elapsedTicks == 0ULL) {
        return 0ULL;
    }
    const uint64_t rate = static_cast<uint64_t>(sampleRateHz);
    const uint64_t maxExtraFrames = (sampleRateHz <= 134217727U)
        ? static_cast<uint64_t>((kMaxExtrapolationMs * sampleRateHz) / 1000U)
        : ((static_cast<uint64_t>(kMaxExtrapolationMs) * rate) / 1000ULL);
    const uint64_t maxExtrapolationTicks =
        (qpcFreq <= (UINT64_MAX / static_cast<uint64_t>(kMaxExtrapolationMs)))
            ? ((qpcFreq * static_cast<uint64_t>(kMaxExtrapolationMs)) / 1000ULL)
            : ((qpcFreq / 1000ULL) * static_cast<uint64_t>(kMaxExtrapolationMs));
    if (maxExtrapolationTicks > 0ULL && elapsedTicks > maxExtrapolationTicks) {
        elapsedTicks = maxExtrapolationTicks;
    }
    const uint64_t wholeSecs  = elapsedTicks / qpcFreq;
    const uint64_t remTicks   = elapsedTicks % qpcFreq;
    const uint64_t fracFrames = MulDivU64Exact(remTicks, rate, qpcFreq);
    uint64_t extraFrames = 0ULL;
    if (wholeSecs > (UINT64_MAX / rate)) {
        extraFrames = maxExtraFrames;
    } else {
        const uint64_t wholeFrames = wholeSecs * rate;
        extraFrames = (fracFrames > UINT64_MAX - wholeFrames)
            ? maxExtraFrames
            : (wholeFrames + fracFrames);
    }
    return (extraFrames > maxExtraFrames) ? maxExtraFrames : extraFrames;
}

} // namespace

// Pure-integer cold /Os zero-fill (0-SIMD safe: uses rep stosq/stosd + byte tail,
// never UCRT AVX memset). Caller MUST pass only pure non-atomic POD byte ranges.
NUDDC_NOINLINE void ZeroBytesNoSimd(void* dst, size_t bytes) noexcept
{
    if (dst == nullptr || bytes == 0U) {
        return;
    }
    uint8_t* p = static_cast<uint8_t*>(dst);
    size_t rem = bytes;
#if defined(_M_X64)
    const size_t qwords = rem >> 3;
    if (qwords > 0U) {
        __stosq(reinterpret_cast<unsigned __int64*>(p), 0ULL, qwords);
        p   += qwords << 3;
        rem &= 7U;
    }
#else
    const size_t dwords = rem >> 2;
    if (dwords > 0U) {
        __stosd(reinterpret_cast<unsigned long*>(p), 0UL, dwords);
        p   += dwords << 2;
        rem &= 3U;
    }
#endif
    volatile uint8_t* tail = p;
    for (size_t i = 0U; i < rem; ++i) {
        tail[i] = 0U;
    }
}

NUDDC_NOINLINE uint64_t GetCachedQpcFrequencyHz() noexcept
{
    uint64_t freq = g_cachedQpcFreqHz.load(std::memory_order_acquire);
    if (freq == 0ULL) {
        LARGE_INTEGER li;
        freq = (QueryPerformanceFrequency(&li) != FALSE && li.QuadPart > 0)
            ? static_cast<uint64_t>(li.QuadPart)
            : 10000000ULL;
        g_cachedQpcFreqHz.store(freq, std::memory_order_release);
    }
    return freq;
}

NUDDC_NOINLINE uint64_t QpcTicksToNanoseconds(uint64_t qpcTicks, uint64_t qpcFrequencyHz) noexcept
{
    if (qpcFrequencyHz == 10000000ULL) {
        if (qpcTicks > (UINT64_MAX / 100ULL)) {
            return UINT64_MAX;
        }
#if defined(_M_IX86)
        const uint32_t lo = static_cast<uint32_t>(qpcTicks);
        const uint32_t hi = static_cast<uint32_t>(qpcTicks >> 32);
        return __emulu(lo, 100U) + (static_cast<uint64_t>(hi * 100U) << 32);
#else
        return qpcTicks * 100ULL;
#endif
    }
    return QpcTicksToNanosecondsSlowCold(qpcTicks, qpcFrequencyHz);
}

NUDDC_NOINLINE RingWatermarks ComputeRingWatermarks(uint32_t asioBufferFrames,
                                     uint32_t activeUrbMs,
                                     uint32_t sampleRateHz,
                                     uint32_t ringCapacityFrames,
                                     uint32_t activeQueueCount,
                                     uint32_t requestedBatch) noexcept
{
    RingWatermarks w{};
    w.usbFloor = ComputeUsbSafetyFloorFrames(activeUrbMs, sampleRateHz, activeQueueCount);
    if (ringCapacityFrames == 0U || asioBufferFrames == 0U) {
        return w;
    }

    const uint32_t halfCap = (ringCapacityFrames / 2U) & ~7U;
    const uint32_t capMinusBuf =
        (ringCapacityFrames > asioBufferFrames)
            ? ((ringCapacityFrames - asioBufferFrames) & ~7U)
            : (ringCapacityFrames & ~7U);
    const uint32_t maxSafeFill =
        (halfCap > 0U) ? (std::min)(capMinusBuf, halfCap) : capMinusBuf;

    const uint64_t buf64     = static_cast<uint64_t>(asioBufferFrames);
    const uint64_t baseLow64 = (std::max)(buf64, static_cast<uint64_t>(w.usbFloor));
    const uint32_t reqBatch  = NormalizeAsioBatchMultiplier(requestedBatch);

    uint32_t effBatch = 1U;
    if (maxSafeFill > 0U && reqBatch > 1U) {
        for (uint32_t m = reqBatch; m > 1U; m >>= 1) {
            if (baseLow64 + buf64 * static_cast<uint64_t>(m) <= static_cast<uint64_t>(maxSafeFill)) {
                effBatch = m;
                break;
            }
        }
    }
    w.effBatchMult = effBatch;

    if (maxSafeFill == 0U) {
        w.targetFill = (std::min)(asioBufferFrames, ringCapacityFrames);
    } else {
        const uint64_t rawDesired64  = baseLow64 + buf64 * static_cast<uint64_t>(effBatch);
        const uint64_t desiredFill64 = (rawDesired64 + 7ULL) & ~7ULL;
        w.targetFill = static_cast<uint32_t>((std::min)(desiredFill64, static_cast<uint64_t>(maxSafeFill)));
    }

    w.lowWaterMark = ComputeNotifyLowWaterMark(w.targetFill,
                                               asioBufferFrames,
                                               w.effBatchMult,
                                               w.usbFloor);
    return w;
}

__declspec(noinline) uint32_t ResolveEffectiveAsioTargetCpu(uint32_t requestedCpu) noexcept
{
    DWORD_PTR procMask = 0;
    DWORD_PTR sysMask  = 0;
    const bool hasProcMask =
        (GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) != FALSE) &&
        (procMask != 0);
    constexpr uint32_t kMaxMaskBits = static_cast<uint32_t>(sizeof(DWORD_PTR) * 8U);
    const uint64_t procMask64 = static_cast<uint64_t>(procMask);
    const uint64_t defCpuSetMask =
        (hasProcMask && (procMask64 & (procMask64 - 1ULL)) != 0ULL)
            ? QueryProcessDefaultCpuSetMaskGroup0()
            : 0ULL;
    return ResolveAutoFollowTargetCpu(requestedCpu,
                                      NUDDC_DEFAULT_ASIO_CPU,
                                      hasProcMask,
                                      procMask64,
                                      kMaxMaskBits,
                                      defCpuSetMask);
}

bool IsProcessHardWsMinEnabled() noexcept
{
    const FnGetProcessWorkingSetSizeEx pGetWsEx = ResolveGetProcessWorkingSetSizeEx();
    if (pGetWsEx == nullptr) {
        return false;
    }
    SIZE_T minWs = 0;
    SIZE_T maxWs = 0;
    DWORD  flags = 0U;
    if (pGetWsEx(GetCurrentProcess(), &minWs, &maxWs, &flags) == FALSE) {
        return false;
    }
    return (flags & kNuddcQuotaHardWsMinEnable) != 0U;
}

NUDDC_NOINLINE bool VerifyCurrentThreadHardPinnedToCpu(uint32_t targetCpu) noexcept
{
    constexpr uint32_t kMaxMaskBits = static_cast<uint32_t>(sizeof(DWORD_PTR) * 8U);
    if (targetCpu < 2U || targetCpu >= kMaxMaskBits) {
        return false;
    }
    const DWORD_PTR targetMask = (static_cast<DWORD_PTR>(1) << targetCpu);
    const HANDLE    hCur       = GetCurrentThread();
    const DWORD_PTR prevMask   = SetThreadAffinityMask(hCur, targetMask);
    if (prevMask == 0) {
        return false;
    }
    if (prevMask != targetMask) {
        // Restore prior affinity mask if the thread was not strictly pinned to targetCpu.
        (void)SetThreadAffinityMask(hCur, prevMask);
        return false;
    }
    return GetCurrentProcessorNumber() == targetCpu;
}

NUDDC_NOINLINE bool ApplyThreadCpuAffinity(HANDLE thread,
                            uint32_t targetLogicalCpu,
                            uint32_t& outAppliedCpu) noexcept
{
    DWORD_PTR procMask = 0;
    DWORD_PTR sysMask  = 0;
    const bool hasProcMask =
        (GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) != FALSE) &&
        (procMask != 0);

    const bool isCurrentThread =
        (thread == GetCurrentThread()) ||
        (GetThreadId(thread) == GetCurrentThreadId());
    const uint32_t curCpu = isCurrentThread ? GetCurrentProcessorNumber() : 0U;
    const uint32_t cpuCount = (targetLogicalCpu == NUDDC_CPU_UNCHANGED)
        ? 0U
        : QueryLogicalProcessorCountGroup0();
    constexpr uint32_t kMaxMaskBits = static_cast<uint32_t>(sizeof(DWORD_PTR) * 8U);

    const CpuAffinityDecision decision = ResolveThreadCpuAffinityDecision(
        targetLogicalCpu,
        cpuCount,
        hasProcMask,
        static_cast<uint64_t>(procMask),
        kMaxMaskBits,
        isCurrentThread,
        curCpu);

    switch (decision.plan) {
    case CpuAffinityPlan::UnpinRestoreProcessMask: {
        // Explicit unpin: clear CPU Sets and restore full process affinity mask.
        (void)TryClearCpuSets(thread);
        bool restored = false;
        if (hasProcMask) {
            restored = (SetThreadAffinityMask(thread, procMask) != 0);
        }
        outAppliedCpu = isCurrentThread
            ? GetCurrentProcessorNumber()
            : (hasProcMask ? LowestAllowedCpuInMask(static_cast<uint64_t>(procMask)) : 0U);
        return restored;
    }

    case CpuAffinityPlan::OutOfRange:
        return false;

    case CpuAffinityPlan::DisallowedByProcessMask:
        // Target CPU is explicitly excluded by host/OS hard ProcessAffinityMask.
        // Do NOT call TryPinWithCpuSets (Windows 10 intersects {target} with procMask = empty
        // and silently keeps running on procMask) and do NOT falsely report targetLogicalCpu.
        outAppliedCpu = decision.fallbackCpu;
        return false;

    case CpuAffinityPlan::HardPinAndCpuSet: {
        // Hard-pin with SetThreadAffinityMask (verified within procMask), paired with
        // SetThreadSelectedCpuSets + SetThreadIdealProcessor for zero off-core migration.
        const DWORD_PTR targetMask = (static_cast<DWORD_PTR>(1) << targetLogicalCpu);
        if (SetThreadAffinityMask(thread, targetMask) != 0) {
            (void)TryPinWithCpuSets(thread, targetLogicalCpu);
            (void)SetThreadIdealProcessor(thread, static_cast<DWORD>(targetLogicalCpu));
            outAppliedCpu = targetLogicalCpu;
            return true;
        }
        // Re-check procMask in case an external controller narrowed it concurrently;
        // report the actual allowed/current CPU honestly instead of targetLogicalCpu.
        DWORD_PTR curProcMask = 0;
        DWORD_PTR curSysMask  = 0;
        if (GetProcessAffinityMask(GetCurrentProcess(), &curProcMask, &curSysMask) != FALSE &&
            curProcMask != 0) {
            const uint32_t nowCpu = isCurrentThread ? GetCurrentProcessorNumber() : 0U;
            if (isCurrentThread &&
                nowCpu < kMaxMaskBits &&
                ((curProcMask & (static_cast<DWORD_PTR>(1) << nowCpu)) != 0)) {
                outAppliedCpu = nowCpu;
            } else {
                outAppliedCpu = LowestAllowedCpuInMask(static_cast<uint64_t>(curProcMask));
            }
        }
        return false;
    }

    case CpuAffinityPlan::CpuSetOnly:
        // Only reached when targetLogicalCpu >= sizeof(DWORD_PTR)*8 (e.g. >= 64 on x64)
        // or when GetProcessAffinityMask failed (e.g. multi-group process).
        if (TryPinWithCpuSets(thread, targetLogicalCpu)) {
            if (targetLogicalCpu < 64U) {
                (void)SetThreadIdealProcessor(thread, static_cast<DWORD>(targetLogicalCpu));
            }
            outAppliedCpu = targetLogicalCpu;
            return true;
        }
        return false;
    }

    return false;
}

MmcssAudioThread::MmcssAudioThread() noexcept
    : m_running(false)
    , m_workerThreadId(0U)
    , m_usingNoMmcss(false)
    , m_lastReportedSamplePos(0ULL)
    , m_cachedQpcFreqHz(0ULL)
{
    static_assert(offsetof(MmcssAudioThread, m_pod) == 0U,
                  "MmcssAudioThread POD prefix must start at offset 0");
    static_assert(sizeof(PodState) <= offsetof(MmcssAudioThread, m_running),
                  "ZeroBytesNoSimd must stop strictly before std::atomic members");
    ZeroBytesNoSimd(&m_pod, sizeof(m_pod));
    m_pod.blockCommitted = true;
    m_pod.activeSimdMode = NUDDC_SIMD_SSE2_NT;
    m_pod.prePinnedCpu   = NUDDC_CPU_UNCHANGED;
}

MmcssAudioThread::~MmcssAudioThread() noexcept
{
    Stop();
}

NUDDC_NOINLINE bool MmcssAudioThread::Start(const MmcssThreadConfig& config) noexcept
{
    if (m_running.load(std::memory_order_acquire)) {
        return false;
    }
    if (m_pod.hThread != nullptr) {
        // Clean up any stale exited thread handle (e.g., after re-entrant stop() inside
        // bufferSwitch() or asynchronous exit on NUDDC_STATE_ERROR). Never self-join.
        if (IsOnWorkerThread()) {
            return false;
        }
        WaitForSingleObject(m_pod.hThread, INFINITE);
        CloseHandle(m_pod.hThread);
        m_pod.hThread = nullptr;
        m_workerThreadId.store(0U, std::memory_order_release);
    }
    // Validate all ring invariants once at startup so hot CommitBufferBlock() can dispatch
    // directly to WriteInterleavedToRingUnchecked() with zero per-block precondition checks.
    if (config.shmHeader == nullptr ||
        config.ringBase == nullptr ||
        config.ringCapacityFrames == 0U ||
        (config.ringCapacityFrames & (config.ringCapacityFrames - 1U)) != 0U ||
        config.asioBufferFrames == 0U ||
        config.asioBufferFrames > config.ringCapacityFrames ||
        config.hNotifyEvent == nullptr ||
        config.interleaveFn == nullptr) {
        return false;
    }

    m_pod.cfg                 = config;
    m_pod.activeInterleaveFn  = config.interleaveFn;
    m_pod.writeFrameIndex     = config.initialWriteFrameIndex;
    m_pod.blocksDone          = 0ULL;
    m_pod.activeSimdMode      = NUDDC_SIMD_SSE2_NT;
    m_pod.pendingBufferIndex  = 0;
    m_pod.inBufferSwitch      = false;
    m_pod.blockCommitted      = true;
    m_pod.hAvrt               = nullptr;
    m_usingNoMmcss.store(false, std::memory_order_release);
    m_pod.prePinnedCpu        = NUDDC_CPU_UNCHANGED;
    m_lastReportedSamplePos.store(0ULL, std::memory_order_relaxed);

    uint64_t qpcFreq = config.shmHeader->Meta.QpcFrequencyHz;
    if (qpcFreq == 0ULL) {
        qpcFreq = GetCachedQpcFrequencyHz();
    }
    m_cachedQpcFreqHz.store(qpcFreq, std::memory_order_release);

    m_running.store(true, std::memory_order_release);

    DWORD threadId = 0;
    // Pass 64 KB initial stack commit WITHOUT STACK_SIZE_PARAM_IS_A_RESERVATION so Windows
    // pre-commits 16 stack pages up front while preserving the full default 1 MB reservation.
    HANDLE hThread = CreateThread(nullptr,
                                  kWorkerStackPreCommitBytes,
                                  &MmcssAudioThread::ThreadEntryProc,
                                  this,
                                  CREATE_SUSPENDED,
                                  &threadId);
    if (hThread == nullptr) {
        m_running.store(false, std::memory_order_release);
        m_pod.cfg.shmHeader    = nullptr;
        m_pod.cfg.ringBase     = nullptr;
        m_pod.cfg.hNotifyEvent = nullptr;
        return false;
    }

    // Site 1/3: Pre-pin suspended worker thread when either an explicit target CPU or
    // single-core host auto-follow resolves to a specific logical core (0 syscalls on
    // public default auto + multi-core hosts).
    const uint32_t initReqCpu    = ShmLoadAcquire32(&config.shmHeader->Consumer.RequestedAsioCpu);
    const uint32_t initTargetCpu = ResolveEffectiveAsioTargetCpu(initReqCpu);
    if (initTargetCpu != NUDDC_CPU_UNCHANGED) {
        uint32_t preAppliedCpu = 0U;
        if (ApplyThreadCpuAffinity(hThread, initTargetCpu, preAppliedCpu)) {
            m_pod.prePinnedCpu = preAppliedCpu;
        }
    }

    // Publish m_pod.hThread, m_workerThreadId, and optional owner running flag BEFORE resuming
    // so the worker thread can never race with Start() on IsOnWorkerThread(), getSamplePosition(),
    // re-entrant stop(), or DetachCurrentThreadHandle().
    m_pod.hThread = hThread;
    m_workerThreadId.store(threadId, std::memory_order_release);
    if (m_pod.cfg.externalRunningFlag != nullptr) {
        m_pod.cfg.externalRunningFlag->store(true, std::memory_order_release);
    }
    if (ResumeThread(hThread) == static_cast<DWORD>(-1)) {
        if (m_pod.cfg.externalRunningFlag != nullptr) {
            m_pod.cfg.externalRunningFlag->store(false, std::memory_order_release);
        }
        m_running.store(false, std::memory_order_release);
        m_workerThreadId.store(0U, std::memory_order_release);
        m_cachedQpcFreqHz.store(0ULL, std::memory_order_release);
        m_pod.hThread                 = nullptr;
        m_pod.cfg.shmHeader           = nullptr;
        m_pod.cfg.ringBase            = nullptr;
        m_pod.cfg.hNotifyEvent        = nullptr;
        m_pod.cfg.externalRunningFlag = nullptr;
        // Thread was created CREATE_SUSPENDED and ResumeThread failed (never executed
        // any user/CRT code or acquired locks); TerminateThread reclaims the suspended handle.
#if defined(_MSC_VER)
#pragma warning(suppress : 6258)
#endif
        (void)TerminateThread(hThread, 0);
        CloseHandle(hThread);
        return false;
    }

    return true;
}

void MmcssAudioThread::RequestAsyncStop() noexcept
{
    m_running.store(false, std::memory_order_release);
    if (m_pod.cfg.hNotifyEvent != nullptr) {
        SetEvent(m_pod.cfg.hNotifyEvent);
    }
}

void MmcssAudioThread::DetachCurrentThreadHandle() noexcept
{
    if (m_pod.hThread != nullptr) {
        CloseHandle(m_pod.hThread);
        m_pod.hThread = nullptr;
    }
    m_running.store(false, std::memory_order_release);
    m_workerThreadId.store(0U, std::memory_order_release);
    m_cachedQpcFreqHz.store(0ULL, std::memory_order_release);
    m_pod.cfg.shmHeader           = nullptr;
    m_pod.cfg.ringBase            = nullptr;
    m_pod.cfg.hNotifyEvent        = nullptr;
    m_pod.cfg.externalRunningFlag = nullptr;
}

NUDDC_NOINLINE void MmcssAudioThread::Stop() noexcept
{
    if (m_pod.hThread == nullptr) {
        m_running.store(false, std::memory_order_release);
        m_cachedQpcFreqHz.store(0ULL, std::memory_order_release);
        return;
    }

    m_running.store(false, std::memory_order_release);
    if (m_pod.cfg.hNotifyEvent != nullptr) {
        SetEvent(m_pod.cfg.hNotifyEvent);
    }

    // Wait until the worker thread exits completely so no host callback can fire after stop().
    // Guard against self-deadlock if a pathological host ever calls stop() inside bufferSwitch().
    if (IsOnWorkerThread()) {
        return;
    }
    WaitForSingleObject(m_pod.hThread, INFINITE);
    CloseHandle(m_pod.hThread);
    m_pod.hThread = nullptr;
    m_workerThreadId.store(0, std::memory_order_release);
    m_cachedQpcFreqHz.store(0ULL, std::memory_order_release);
    m_pod.cfg.shmHeader           = nullptr;
    m_pod.cfg.ringBase            = nullptr;
    m_pod.cfg.hNotifyEvent        = nullptr;
    m_pod.cfg.externalRunningFlag = nullptr;
}

bool MmcssAudioThread::HasThreadHandle() const noexcept
{
    return (m_pod.hThread != nullptr);
}

bool MmcssAudioThread::HasActiveWorkerId() const noexcept
{
    return (m_workerThreadId.load(std::memory_order_acquire) != 0U);
}

bool MmcssAudioThread::IsUsingNoMmcss() const noexcept
{
    return m_usingNoMmcss.load(std::memory_order_acquire);
}

__declspec(noinline) void MmcssAudioThread::FallbackEnrollMmcssCold() noexcept
{
    if (!m_usingNoMmcss.load(std::memory_order_acquire)) {
        return;
    }
    m_usingNoMmcss.store(false, std::memory_order_release);
    m_pod.liveTuning.baseProdFlags &= ~NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE;
    if (m_pod.cfg.shmHeader != nullptr) {
        const uint32_t curFlags   = ShmLoadAcquire32(&m_pod.cfg.shmHeader->Producer.ProducerFlags);
        const uint32_t waitingBit = curFlags & NUDDC_PROD_FLAG_WAITING;
        const uint32_t newFlags   = (curFlags & ~NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE) | waitingBit;
        m_pod.liveTuning.baseProdFlags = newFlags & ~NUDDC_PROD_FLAG_WAITING;
        ShmStoreRelease32(&m_pod.cfg.shmHeader->Producer.ProducerFlags, newFlags);
        if (waitingBit != 0U) {
            // Preserve Dekker StoreLoad ordering while WAITING remains armed.
            ShmStoreLoadFenceStackLocal();
        }
    }
    if (m_pod.hAvrt == nullptr) {
        DWORD taskIndex = 0;
        HANDLE hAvrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        if (hAvrt != nullptr) {
            AvSetMmThreadPriority(hAvrt, AVRT_PRIORITY_CRITICAL);
            m_pod.hAvrt = hAvrt;
        } else {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        }
        (void)SetThreadPriorityBoost(GetCurrentThread(), TRUE);
        DisableThreadPowerThrottling(GetCurrentThread());
    }
}

NUDDC_NOINLINE uint64_t MmcssAudioThread::ResolveQpcFreqCold(
    const NUDDC_SHM_HEADER* shmHeader) const noexcept
{
    uint64_t qpcFreq = (shmHeader != nullptr) ? shmHeader->Meta.QpcFrequencyHz : 0ULL;
    if (qpcFreq == 0ULL) {
        qpcFreq = GetCachedQpcFrequencyHz();
    }
    return qpcFreq;
}

NUDDC_NOINLINE void MmcssAudioThread::ReadNullShmPositionCold(
    uint64_t qpcFreq,
    _Out_ TimingSnapshot& out) const noexcept
{
    LARGE_INTEGER nowLi;
    const uint64_t nowQpc =
        (QueryPerformanceCounter(&nowLi) != FALSE && nowLi.QuadPart > 0)
            ? static_cast<uint64_t>(nowLi.QuadPart)
            : 0ULL;
    out.samplePosition = 0ULL;
    out.systemTimeNs   = QpcTicksToNanoseconds(nowQpc, qpcFreq);
}

NUDDC_NOINLINE void MmcssAudioThread::ReadLegacyTimingSnapshotCold(
    NUDDC_SHM_HEADER* shmHeader,
    _Out_ uint64_t& outPresented,
    _Out_ uint64_t& outDpcQpc) noexcept
{
    uint64_t presented  = 0ULL;
    uint64_t dpcQpc     = 0ULL;
    bool     consistent = false;
    for (int attempt = 0; attempt < 6; ++attempt) {
        const uint64_t p1 = ShmLoadAcquire64(&shmHeader->Consumer.PresentedFrames);
        const uint64_t t1 = ShmLoadAcquire64(&shmHeader->Consumer.LastDpcQpcTicks);
        const uint64_t p2 = ShmLoadAcquire64(&shmHeader->Consumer.PresentedFrames);
        const uint64_t t2 = ShmLoadAcquire64(&shmHeader->Consumer.LastDpcQpcTicks);
        if (p1 == p2 && t1 == t2) {
            presented  = p1;
            dpcQpc     = t1;
            consistent = true;
            break;
        }
        presented = p2;
        dpcQpc    = t2;
    }
    outPresented = presented;
    outDpcQpc    = consistent ? dpcQpc : 0ULL;
}

NUDDC_NOINLINE uint64_t MmcssAudioThread::ReadNon10MHzTimingCold(
    uint64_t presented,
    uint64_t dpcQpc,
    uint64_t nowQpc,
    uint64_t qpcFreq,
    uint32_t sampleRateHz,
    _Out_ uint64_t& outSystemTimeNs) noexcept
{
    outSystemTimeNs = QpcTicksToNanosecondsSlowCold(nowQpc, qpcFreq);
    if (dpcQpc != 0ULL && nowQpc > dpcQpc && qpcFreq != 0ULL && sampleRateHz != 0U) {
        const uint64_t extraFrames =
            ExtrapolateFramesNon10MHzCold(nowQpc - dpcQpc, qpcFreq, sampleRateHz);
        return (extraFrames > UINT64_MAX - presented) ? UINT64_MAX : (presented + extraFrames);
    }
    return presented;
}

void MmcssAudioThread::ResetPositionTracking() noexcept
{
    m_lastReportedSamplePos.store(0ULL, std::memory_order_relaxed);
}

#if defined(_MSC_VER) && !defined(_DEBUG)
#pragma optimize("s", off)
#pragma optimize("t", on)
#endif

#if defined(_MSC_VER)
#pragma code_seg(".text$01hot")
#endif

NUDDC_NOINLINE void MmcssAudioThread::ReadInterpolatedPositionInto(
    NUDDC_SHM_HEADER* shmHeader,
    uint32_t sampleRateHz,
    _Out_ TimingSnapshot& out) const noexcept
{
    uint64_t qpcFreq = m_cachedQpcFreqHz.load(std::memory_order_acquire);
    if (qpcFreq == 0ULL) {
        qpcFreq = ResolveQpcFreqCold(shmHeader);
    }

    if (shmHeader == nullptr) {
        ReadNullShmPositionCold(qpcFreq, out);
        return;
    }

    // Lock-free consistent snapshot of (PresentedFrames, LastDpcQpcTicks).
    // Uses Consumer.TimingSeq seqlock (odd = kernel DPC writing, even > 0 = stable)
    // to eliminate torn (P_new, T_old) snapshots that cause +1 URB extrapolation spikes.
    // Legacy stack temporaries are scoped strictly inside the cold seq1 == 0U branch
    // so the hot path keeps presented/dpcQpc in integer registers with 0 XMM/movlpd.
    uint64_t presented = 0ULL;
    uint64_t dpcQpc    = 0ULL;

    const uint32_t initialSeq = ShmLoadAcquire32(&shmHeader->Consumer.TimingSeq);
    if (initialSeq != 0U) {
        uint32_t seq1       = initialSeq;
        bool     consistent = false;
        for (int attempt = 0; attempt < 16; ++attempt) {
            if (attempt > 0) {
                seq1 = ShmLoadAcquire32(&shmHeader->Consumer.TimingSeq);
            }
            if ((seq1 & 1U) != 0U) {
                _mm_pause();
                continue;
            }
            const uint64_t p = ShmLoadAcquire64(&shmHeader->Consumer.PresentedFrames);
            const uint64_t t = ShmLoadAcquire64(&shmHeader->Consumer.LastDpcQpcTicks);
            // Mandatory compiler barrier (MSVC _ReadWriteBarrier) between payload loads and
            // closing TimingSeq load so payload reads cannot be reordered past seq2.
            std::atomic_signal_fence(std::memory_order_acquire);
            const uint32_t seq2 = ShmLoadAcquire32(&shmHeader->Consumer.TimingSeq);
            if (seq1 == seq2) {
                presented  = p;
                dpcQpc     = t;
                consistent = true;
                break;
            }
            _mm_pause();
        }
        if (!consistent) {
            // Exhausted 16 spin attempts while writer stayed active: use latest presented
            // count without extrapolating against a potentially torn QPC timestamp.
            presented = ShmLoadAcquire64(&shmHeader->Consumer.PresentedFrames);
            dpcQpc    = 0ULL;
        }
    } else {
        uint64_t legacyPresented;
        uint64_t legacyDpcQpc;
        ReadLegacyTimingSnapshotCold(shmHeader, legacyPresented, legacyDpcQpc);
        presented = legacyPresented;
        dpcQpc    = legacyDpcQpc;
    }

    // Sample QPC AFTER reading the SHM snapshot so nowQpc >= dpcQpc holds for the latest DPC.
    LARGE_INTEGER nowLi;
    const uint64_t nowQpc =
        (QueryPerformanceCounter(&nowLi) != FALSE && nowLi.QuadPart > 0)
            ? static_cast<uint64_t>(nowLi.QuadPart)
            : 0ULL;

    // Single unified 10 MHz QPC check; non-10 MHz path is outlined to cold /Os.
    // out.systemTimeNs is stored BEFORE the monotonic CAS and out.samplePosition AFTER it
    // as two independent 8B GPR stores (0 XMM, 0 16B copy, 0 STLF stall).
    uint64_t samplePos = presented;
    if (qpcFreq == 10000000ULL) {
        uint64_t systemTimeNs = UINT64_MAX;
        if (nowQpc <= (UINT64_MAX / 100ULL)) {
#if defined(_M_IX86)
            const uint32_t lo = static_cast<uint32_t>(nowQpc);
            const uint32_t hi = static_cast<uint32_t>(nowQpc >> 32);
            systemTimeNs = __emulu(lo, 100U) + (static_cast<uint64_t>(hi * 100U) << 32);
#else
            systemTimeNs = nowQpc * 100ULL;
#endif
        }
        out.systemTimeNs = systemTimeNs;

        if (dpcQpc != 0ULL && nowQpc > dpcQpc && sampleRateHz != 0U) {
            const uint64_t elapsedTicks = nowQpc - dpcQpc;
            const uint64_t clampedTicks =
                (elapsedTicks > static_cast<uint64_t>(kMaxExtrapolationTicks10MHz))
                    ? static_cast<uint64_t>(kMaxExtrapolationTicks10MHz)
                    : elapsedTicks;
            uint32_t fastFrames  = 0U;
            uint64_t extraFrames = 0ULL;
            if (TryExtrapolateFrames10MHzU32(clampedTicks, sampleRateHz, fastFrames)) {
                extraFrames = static_cast<uint64_t>(fastFrames);
            } else {
                extraFrames = ExtrapolateFramesNon10MHzCold(clampedTicks, 10000000ULL, sampleRateHz);
            }
            samplePos = (extraFrames > UINT64_MAX - presented) ? UINT64_MAX : (presented + extraFrames);
        }
    } else {
        samplePos = ReadNon10MHzTimingCold(presented, dpcQpc, nowQpc, qpcFreq, sampleRateHz, out.systemTimeNs);
    }

    // Enforce monotonic non-decreasing sample position across concurrent readers.
    uint64_t prev = m_lastReportedSamplePos.load(std::memory_order_relaxed);
    while (samplePos > prev &&
           !m_lastReportedSamplePos.compare_exchange_weak(
               prev, samplePos, std::memory_order_relaxed)) {
    }
    if (samplePos < prev) {
        samplePos = prev;
    }

    out.samplePosition = samplePos;
}

void MmcssAudioThread::CommitBufferBlock(int32_t doubleBufferIndex) noexcept
{
    const uint32_t bufIdx = (doubleBufferIndex != 0) ? 1U : 0U;
    const int32_t* ch0    = m_pod.cfg.channelBuffers[0][bufIdx];
    const int32_t* ch1    = m_pod.cfg.channelBuffers[1][bufIdx];

    WriteInterleavedToRingUnchecked(m_pod.activeInterleaveFn,
                                    m_pod.cfg.ringBase,
                                    m_pod.cfg.ringCapacityFrames,
                                    m_pod.writeFrameIndex,
                                    ch0,
                                    ch1,
                                    m_pod.cfg.asioBufferFrames);

    m_pod.writeFrameIndex += static_cast<uint64_t>(m_pod.cfg.asioBufferFrames);
    m_pod.blocksDone      += 1ULL;

    // Store ProducerBlocksDone BEFORE the single Release store to WriteFrameIndex so the
    // Producer cache line is published once per block (eliminates double MESI RFO bounce).
    NUDDC_SHM_HEADER* const shmHeader = m_pod.cfg.shmHeader;
    ShmStoreRelaxed64(&shmHeader->Producer.ProducerBlocksDone, m_pod.blocksDone);
    ShmStoreRelease64(&shmHeader->Producer.WriteFrameIndex, m_pod.writeFrameIndex);
}

#if defined(_MSC_VER)
#pragma code_seg()
#if !defined(_DEBUG)
#pragma optimize("t", off)
#pragma optimize("s", on)
#endif
#endif

void MmcssAudioThread::ApplyRequestedAffinity(uint32_t requestedCpu,
                                              uint32_t& lastRequestedCpu,
                                              uint32_t& currentAppliedCpu) noexcept
{
    lastRequestedCpu = requestedCpu;
    // Site 3/3: Resolve effective CPU with single-core auto-follow support.
    const uint32_t targetCpu = ResolveEffectiveAsioTargetCpu(requestedCpu);

    uint32_t appliedCpu = currentAppliedCpu;
    bool pinned = ApplyThreadCpuAffinity(GetCurrentThread(), targetCpu, appliedCpu);
    if (m_usingNoMmcss.load(std::memory_order_acquire)) {
        if (targetCpu == NUDDC_CPU_UNCHANGED ||
            targetCpu < 2U ||
            !pinned ||
            !VerifyCurrentThreadHardPinnedToCpu(targetCpu)) {
            FallbackEnrollMmcssCold();
            if (targetCpu != NUDDC_CPU_UNCHANGED) {
                pinned = ApplyThreadCpuAffinity(GetCurrentThread(), targetCpu, appliedCpu);
            } else {
                appliedCpu = GetCurrentProcessorNumber();
            }
        }
    }
    if (!pinned && appliedCpu == 0xFFFFFFFFU) {
        appliedCpu = GetCurrentProcessorNumber();
    }
    if (pinned || appliedCpu != currentAppliedCpu) {
        currentAppliedCpu = appliedCpu;
        ShmStoreRelease32(&m_pod.cfg.shmHeader->Producer.ActiveAsioCpuIndex, currentAppliedCpu);
    }
}

__declspec(noinline) void MmcssAudioThread::InitRunLoopCold(uint32_t initReqCpu,
                                                            uint32_t initTargetCpu,
                                                            bool postMmcssApplied,
                                                            uint32_t postMmcssCpu) noexcept
{
    RunLoopLiveState& st = m_pod.liveTuning;
    ZeroBytesNoSimd(&st, sizeof(st));

    // 1. Capture ActiveTuningGen FIRST with acquire semantics BEFORE reading any tuning
    //    field so a concurrent startup SET_TUNING_LIVE cannot slip past SyncLiveTuningCold().
    st.lastTuningGen = ShmLoadAcquire32(&m_pod.cfg.shmHeader->Consumer.ActiveTuningGen);

    // 2. Apply initial target CPU affinity (public default: auto / OS scheduler; single-core
    //    host auto-follows that isolated core). Reuse ThreadEntryProc's post-MMCSS pin when
    //    RequestedAsioCpu did not change mid-startup to avoid a duplicate affinity round-trip.
    st.lastRequestedCpu = ShmLoadAcquire32(&m_pod.cfg.shmHeader->Consumer.RequestedAsioCpu);
    const uint32_t initialTargetCpu = (st.lastRequestedCpu == initReqCpu)
        ? initTargetCpu
        : ResolveEffectiveAsioTargetCpu(st.lastRequestedCpu);

    if (initialTargetCpu != NUDDC_CPU_UNCHANGED) {
        if (m_usingNoMmcss.load(std::memory_order_acquire)) {
            if (initialTargetCpu < 2U || !VerifyCurrentThreadHardPinnedToCpu(initialTargetCpu)) {
                FallbackEnrollMmcssCold();
                if (!ApplyThreadCpuAffinity(GetCurrentThread(), initialTargetCpu, st.currentAppliedCpu)) {
                    st.currentAppliedCpu = GetCurrentProcessorNumber();
                }
            } else {
                st.currentAppliedCpu = initialTargetCpu;
            }
        } else if (st.lastRequestedCpu == initReqCpu && postMmcssApplied) {
            st.currentAppliedCpu = postMmcssCpu;
        } else if (!ApplyThreadCpuAffinity(GetCurrentThread(), initialTargetCpu, st.currentAppliedCpu)) {
            // Fallback if target CPU exceeds logical CPU count or is blocked by process mask.
            st.currentAppliedCpu = GetCurrentProcessorNumber();
        }
    } else {
        if (m_usingNoMmcss.load(std::memory_order_acquire)) {
            FallbackEnrollMmcssCold();
        }
        st.currentAppliedCpu = GetCurrentProcessorNumber();
    }
    ShmStoreRelease32(&m_pod.cfg.shmHeader->Producer.ActiveAsioCpuIndex, st.currentAppliedCpu);

    // 2b. Publish live NO_MMCSS_ACTIVE state in ProducerFlags via single Release write
    //     and seed st.baseProdFlags so hot RunLoop() Dekker handshakes need zero SHM reads
    //     and remain consistent if FallbackEnrollMmcssCold() runs during SyncLiveTuningCold().
    {
        const uint32_t initProdFlags = ShmLoadAcquire32(&m_pod.cfg.shmHeader->Producer.ProducerFlags);
        const uint32_t baseClean =
            initProdFlags & ~(NUDDC_PROD_FLAG_WAITING | NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE);
        st.baseProdFlags = m_usingNoMmcss.load(std::memory_order_acquire)
            ? (baseClean | NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE)
            : baseClean;
        if (st.baseProdFlags != initProdFlags) {
            ShmStoreRelease32(&m_pod.cfg.shmHeader->Producer.ProducerFlags, st.baseProdFlags);
        }
    }

    // 3. Select initial SIMD interleave kernel and ASIO batch refill multiplier
    //    from packed Consumer.RequestedSimdMode.
    st.lastPackedAsioMode = ShmLoadAcquire32(&m_pod.cfg.shmHeader->Consumer.RequestedSimdMode);
    const uint32_t initSimdMode = NUDDC_SHM_UNPACK_SIMD_MODE(st.lastPackedAsioMode);
    const uint32_t activeBatchMult = NUDDC_ASIO_BATCH_CODE_TO_MULT(
        NUDDC_SHM_UNPACK_BATCH_CODE(st.lastPackedAsioMode));

    m_pod.activeSimdMode     = initSimdMode;
    m_pod.activeInterleaveFn = ResolvePcmS32InterleaverForMode(initSimdMode);

    // 4. Cache ActiveUrbMs / ActiveQueueCount / batchMult / targetFill / lowWaterMark
    //    so steady-state wakeups execute zero 64-bit divisions.
    st.defaultQueueCount =
        (m_pod.cfg.initialQueueCount >= NUDDC_MIN_QUEUE_COUNT && m_pod.cfg.initialQueueCount <= NUDDC_MAX_QUEUE_COUNT)
            ? m_pod.cfg.initialQueueCount
            : 3U;
    uint32_t activeUrbMs = ShmLoadAcquire32(&m_pod.cfg.shmHeader->Consumer.ActiveUrbMs);
    if (activeUrbMs < NUDDC_MIN_URB_MS || activeUrbMs > NUDDC_MAX_URB_MS) {
        activeUrbMs = (m_pod.cfg.initialUrbMs >= NUDDC_MIN_URB_MS && m_pod.cfg.initialUrbMs <= NUDDC_MAX_URB_MS)
            ? m_pod.cfg.initialUrbMs
            : 8U;
    }
    uint32_t activeQueueCount = ShmLoadAcquire32(&m_pod.cfg.shmHeader->Consumer.ActiveQueueCount);
    if (activeQueueCount < NUDDC_MIN_QUEUE_COUNT || activeQueueCount > NUDDC_MAX_QUEUE_COUNT) {
        activeQueueCount = st.defaultQueueCount;
    }

    st.lastActiveUrbMs      = activeUrbMs;
    st.lastActiveQueueCount = activeQueueCount;
    st.lastBatchMult        = activeBatchMult;
    const RingWatermarks wm = ComputeRingWatermarks(m_pod.cfg.asioBufferFrames,
                                                    activeUrbMs,
                                                    m_pod.cfg.sampleRateHz,
                                                    m_pod.cfg.ringCapacityFrames,
                                                    activeQueueCount,
                                                    activeBatchMult);
    st.effBatchMult         = wm.effBatchMult;
    st.targetFill           = wm.targetFill;
    st.lowWaterMark         = wm.lowWaterMark;
    st.lastNotifyThreshold  = ShmLoadAcquire32(&m_pod.cfg.shmHeader->Producer.NotifyThreshold);
    if (st.lowWaterMark != st.lastNotifyThreshold) {
        st.lastNotifyThreshold = st.lowWaterMark;
        ShmStoreRelease32(&m_pod.cfg.shmHeader->Producer.NotifyThreshold, st.lowWaterMark);
    }

    st.blockMs = (m_pod.cfg.sampleRateHz > 0U)
        ? static_cast<uint32_t>((static_cast<uint64_t>(m_pod.cfg.asioBufferFrames) * 1000ULL) /
                                static_cast<uint64_t>(m_pod.cfg.sampleRateHz))
        : 20U;
    st.waitTimeoutMs          = CalcAsioWaitTimeoutMs(st.blockMs, st.effBatchMult);
    st.latencyChangedPending  = false;
    st.tuningGenCheckPrefBuf  = false;
    st.hasPrefBufCheck        = (m_pod.cfg.onCheckPrefBufChange != nullptr);
    st.callTimeInfo           = (m_pod.cfg.useTimeInfo || m_pod.cfg.callbacks.bufferSwitch == nullptr) &&
                                (m_pod.cfg.callbacks.bufferSwitchTimeInfo != nullptr);
    st.prefBufPollBlockStride =
        (m_pod.cfg.sampleRateHz > 0U && m_pod.cfg.asioBufferFrames > 0U)
            ? static_cast<uint32_t>(
                  (static_cast<uint64_t>(m_pod.cfg.sampleRateHz) +
                   static_cast<uint64_t>(m_pod.cfg.asioBufferFrames) - 1ULL) /
                  static_cast<uint64_t>(m_pod.cfg.asioBufferFrames))
            : 1U;
    if (st.prefBufPollBlockStride == 0U) {
        st.prefBufPollBlockStride = 1U;
    }
    st.nextPrefBufPollBlock   = static_cast<uint64_t>(st.prefBufPollBlockStride);
    st.lastPrefBufPollTick    = GetTickCount64();

    // 5. Prepare off-stack ASIOTime and pre-encoded IEEE-754 integer bit patterns ONCE
    //    outside RunLoop() so steady-state bufferSwitchTimeInfo uses zero XMM on x64.
    ZeroBytesNoSimd(&m_pod.asioTime, sizeof(m_pod.asioTime));
    const double one   = 1.0;
    const double srDbl = static_cast<double>(m_pod.cfg.sampleRateHz);
    std::memcpy(&st.speedBits, &one, sizeof(st.speedBits));
    std::memcpy(&st.sampleRateBits, &srDbl, sizeof(st.sampleRateBits));
    std::memcpy(&m_pod.asioTime.timeInfo.speed, &st.speedBits, sizeof(st.speedBits));
    std::memcpy(&m_pod.asioTime.timeInfo.sampleRate, &st.sampleRateBits, sizeof(st.sampleRateBits));
}

__declspec(noinline) void MmcssAudioThread::SyncLiveTuningCold(uint32_t tuningGen) noexcept
{
    RunLoopLiveState& st = m_pod.liveTuning;
    const bool genAdvanced = (tuningGen != 0U && tuningGen != st.lastTuningGen);
    const uint32_t activeUrbRaw   = ShmLoadAcquire32(&m_pod.cfg.shmHeader->Consumer.ActiveUrbMs);
    const uint32_t activeQueueRaw = ShmLoadAcquire32(&m_pod.cfg.shmHeader->Consumer.ActiveQueueCount);
    const uint32_t requestedCpu   = ShmLoadAcquire32(&m_pod.cfg.shmHeader->Consumer.RequestedAsioCpu);
    const uint32_t packedAsioMode = ShmLoadAcquire32(&m_pod.cfg.shmHeader->Consumer.RequestedSimdMode);

    const uint32_t fallbackUrbMs =
        (m_pod.cfg.initialUrbMs >= NUDDC_MIN_URB_MS && m_pod.cfg.initialUrbMs <= NUDDC_MAX_URB_MS)
            ? m_pod.cfg.initialUrbMs
            : 8U;
    const uint32_t curUrbMs =
        (activeUrbRaw >= NUDDC_MIN_URB_MS && activeUrbRaw <= NUDDC_MAX_URB_MS)
            ? activeUrbRaw
            : fallbackUrbMs;
    const uint32_t curQueueCount =
        (activeQueueRaw >= NUDDC_MIN_QUEUE_COUNT && activeQueueRaw <= NUDDC_MAX_QUEUE_COUNT)
            ? activeQueueRaw
            : st.defaultQueueCount;

    st.lastTuningGen = tuningGen;
    if (genAdvanced && st.hasPrefBufCheck) {
        st.tuningGenCheckPrefBuf = true;
    }

    if (requestedCpu != st.lastRequestedCpu) {
        ApplyRequestedAffinity(requestedCpu, st.lastRequestedCpu, st.currentAppliedCpu);
    } else if (m_usingNoMmcss.load(std::memory_order_acquire)) {
        // Detect external affinity widening / process-mask change while in B-1 NO-MMCSS mode
        // and immediately restore standard MMCSS "Pro Audio" protection.
        const uint32_t expectedTargetCpu = ResolveEffectiveAsioTargetCpu(requestedCpu);
        if (expectedTargetCpu == NUDDC_CPU_UNCHANGED ||
            expectedTargetCpu < 2U ||
            expectedTargetCpu != st.currentAppliedCpu ||
            !VerifyCurrentThreadHardPinnedToCpu(st.currentAppliedCpu)) {
            FallbackEnrollMmcssCold();
            const uint32_t actualCpu = GetCurrentProcessorNumber();
            st.currentAppliedCpu = actualCpu;
            ShmStoreRelease32(&m_pod.cfg.shmHeader->Producer.ActiveAsioCpuIndex, actualCpu);
        }
    }

    if (curUrbMs == st.lastActiveUrbMs &&
        curQueueCount == st.lastActiveQueueCount &&
        packedAsioMode == st.lastPackedAsioMode) {
        return;
    }

    uint32_t curBatchMult = st.lastBatchMult;
    if (packedAsioMode != st.lastPackedAsioMode) {
        st.lastPackedAsioMode = packedAsioMode;

        const uint32_t newSimdMode = NUDDC_SHM_UNPACK_SIMD_MODE(packedAsioMode);
        if (newSimdMode != m_pod.activeSimdMode) {
            m_pod.activeSimdMode     = newSimdMode;
            m_pod.activeInterleaveFn = ResolvePcmS32InterleaverForMode(newSimdMode);
        }

        curBatchMult = NUDDC_ASIO_BATCH_CODE_TO_MULT(
            NUDDC_SHM_UNPACK_BATCH_CODE(packedAsioMode));
    }

    if (curUrbMs != st.lastActiveUrbMs ||
        curQueueCount != st.lastActiveQueueCount ||
        curBatchMult != st.lastBatchMult) {
        const uint32_t prevUrbMs      = st.lastActiveUrbMs;
        const uint32_t prevQueueCount = st.lastActiveQueueCount;
        const uint32_t prevEffBatch   = st.effBatchMult;
        const uint32_t prevTargetFill = st.targetFill;
        const uint32_t prevLowWater   = st.lowWaterMark;

        st.lastActiveUrbMs      = curUrbMs;
        st.lastActiveQueueCount = curQueueCount;
        st.lastBatchMult        = curBatchMult;
        const RingWatermarks wm = ComputeRingWatermarks(m_pod.cfg.asioBufferFrames,
                                                        curUrbMs,
                                                        m_pod.cfg.sampleRateHz,
                                                        m_pod.cfg.ringCapacityFrames,
                                                        curQueueCount,
                                                        curBatchMult);
        st.effBatchMult         = wm.effBatchMult;
        st.targetFill           = wm.targetFill;
        st.lowWaterMark         = wm.lowWaterMark;
        st.waitTimeoutMs        = CalcAsioWaitTimeoutMs(st.blockMs, st.effBatchMult);
        if (st.lowWaterMark != st.lastNotifyThreshold) {
            st.lastNotifyThreshold = st.lowWaterMark;
            ShmStoreRelease32(&m_pod.cfg.shmHeader->Producer.NotifyThreshold, st.lowWaterMark);
        }
        if (curUrbMs != prevUrbMs ||
            curQueueCount != prevQueueCount ||
            st.effBatchMult != prevEffBatch ||
            st.targetFill != prevTargetFill ||
            st.lowWaterMark != prevLowWater) {
            st.latencyChangedPending = true;
        }
    }
}

__declspec(noinline) void MmcssAudioThread::DispatchPostRefillNotificationsCold() noexcept
{
    RunLoopLiveState& st = m_pod.liveTuning;
    if (st.latencyChangedPending) {
        st.latencyChangedPending = false;
        if (m_pod.cfg.notifyLatenciesChanged) {
            if (m_pod.cfg.onLatenciesChanged != nullptr) {
                m_pod.cfg.onLatenciesChanged(m_pod.cfg.latenciesChangedCtx, m_pod.cfg.callbacks.asioMessage);
            }
#if !defined(NUDDC_ASIO_DLL_BUILD)
            else if (m_pod.cfg.callbacks.asioMessage != nullptr) {
                LaunchStandaloneAsyncAsioMessage(m_pod.cfg.callbacks.asioMessage, kAsioLatenciesChanged);
            }
#endif
        }
    }
    if (st.hasPrefBufCheck &&
        (st.tuningGenCheckPrefBuf || m_pod.blocksDone >= st.nextPrefBufPollBlock)) {
        const uint64_t nowTick = GetTickCount64();
        if (st.tuningGenCheckPrefBuf || (nowTick - st.lastPrefBufPollTick) >= 1000ULL) {
            st.tuningGenCheckPrefBuf = false;
            st.lastPrefBufPollTick   = nowTick;
            st.nextPrefBufPollBlock  = m_pod.blocksDone + static_cast<uint64_t>(st.prefBufPollBlockStride);
            (void)m_pod.cfg.onCheckPrefBufChange(m_pod.cfg.prefBufCheckCtx);
        } else if (m_pod.blocksDone >= st.nextPrefBufPollBlock) {
            st.nextPrefBufPollBlock = m_pod.blocksDone + 1ULL;
        }
    }
}

DWORD WINAPI MmcssAudioThread::ThreadEntryProc(LPVOID param) noexcept
{
    auto* self = static_cast<MmcssAudioThread*>(param);
    if (self == nullptr) {
        return 0;
    }

    const MmcssThreadConfig::WorkerExitFinalFn exitFinalFn  = self->m_pod.cfg.onWorkerExitFinal;
    void* const                                exitFinalCtx = self->m_pod.cfg.workerExitCtx;

    self->m_workerThreadId.store(GetCurrentThreadId(), std::memory_order_release);

    // Site 2/3: Resolve effective target CPU (single-core auto-follow or explicit pin)
    // and ensure hard pin is active before evaluating B-1 dedicated-core NO-MMCSS guards.
    const uint32_t initReqCpu    = ShmLoadAcquire32(&self->m_pod.cfg.shmHeader->Consumer.RequestedAsioCpu);
    const uint32_t initTargetCpu = ResolveEffectiveAsioTargetCpu(initReqCpu);
    if (initTargetCpu != NUDDC_CPU_UNCHANGED && self->m_pod.prePinnedCpu != initTargetCpu) {
        uint32_t preApplied = 0U;
        (void)ApplyThreadCpuAffinity(GetCurrentThread(), initTargetCpu, preApplied);
    }

    // 1. Dedicated-core NO-MMCSS opt-in (strict 5-guard gate, default OFF) vs standard
    //    MMCSS "Pro Audio" + AVRT_PRIORITY_CRITICAL (never calling timeBeginPeriod),
    //    with Windows dynamic priority boosting disabled for deterministic scheduling.
    bool useNoMmcss = false;
    if (self->m_pod.cfg.noMmcssDedicatedCoreOptIn) {
        const bool     hardPinnedVerified = VerifyCurrentThreadHardPinnedToCpu(initTargetCpu);
        const uint32_t cpuCountGroup0     = QueryLogicalProcessorCountGroup0();
        const DWORD    priorityClass      = GetPriorityClass(GetCurrentProcess());
        const bool     hardWsMinEnabled   = IsProcessHardWsMinEnabled();
        if (ShouldUseDedicatedCoreNoMmcss(self->m_pod.cfg.noMmcssDedicatedCoreOptIn,
                                          hardPinnedVerified,
                                          cpuCountGroup0,
                                          priorityClass,
                                          self->m_pod.cfg.memoryPinned,
                                          hardWsMinEnabled)) {
            if (SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL) != FALSE) {
                useNoMmcss = true;
            }
        }
    }

    self->m_pod.hAvrt = nullptr;
    self->m_usingNoMmcss.store(useNoMmcss, std::memory_order_release);

    bool     postMmcssApplied = false;
    uint32_t postMmcssCpu     = 0U;
    if (!useNoMmcss) {
        DWORD taskIndex = 0;
        HANDLE hAvrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        if (hAvrt != nullptr) {
            AvSetMmThreadPriority(hAvrt, AVRT_PRIORITY_CRITICAL);
            self->m_pod.hAvrt = hAvrt;
        } else {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        }
        // Re-apply explicit or auto-followed CPU pin after MMCSS enrollment because
        // Windows 10 AvSetMmThreadPriority can reset pre-pin affinity.
        if (initTargetCpu != NUDDC_CPU_UNCHANGED) {
            postMmcssApplied = ApplyThreadCpuAffinity(GetCurrentThread(), initTargetCpu, postMmcssCpu);
        }
    }
    (void)SetThreadPriorityBoost(GetCurrentThread(), TRUE);
    DisableThreadPowerThrottling(GetCurrentThread());

    // Pre-touch & VirtualLock 32 KiB of committed worker stack pages (2-stage VirtualQuery
    // verified) so RT callback frames never incur stack page faults during playback.
    ScopedRtStackLock rtStackLock;
    (void)rtStackLock.LockCurrentThreadStackPages(ScopedRtStackLock::kDefaultStackLockBytes);

    // Elevate host process QoS (HighQoS + MemoryPriority NORMAL) strictly for
    // the duration of playback.
    ScopedPlaybackProcessQos processQosGuard(GetGlobalPlaybackProcessQos());

    // Initialize off-stack tuning & ASIOTime state before entering the pure hot RunLoop().
    self->InitRunLoopCold(initReqCpu, initTargetCpu, postMmcssApplied, postMmcssCpu);
    const bool kernelAbortedUnexpectedly = self->RunLoop();

    // Explicitly unlock RT stack pages right after RunLoop() returns (strictly BEFORE
    // exitFinalFn / FreeLibraryAndExitThread); RAII destructor remains as safety net.
    rtStackLock.Unlock();

    self->m_pod.inBufferSwitch = false;
    self->m_pod.blockCommitted = true;
    if (self->m_pod.hAvrt != nullptr) {
        AvRevertMmThreadCharacteristics(self->m_pod.hAvrt);
        self->m_pod.hAvrt = nullptr;
    }
    if (self->m_usingNoMmcss.exchange(false, std::memory_order_acq_rel)) {
        self->m_pod.liveTuning.baseProdFlags &= ~NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE;
        // Clear ONLY bit 3 without disturbing ProducerFlags == 0U already written by re-entrant stop().
        if (self->m_pod.cfg.shmHeader != nullptr) {
            const uint32_t curFlags = ShmLoadAcquire32(&self->m_pod.cfg.shmHeader->Producer.ProducerFlags);
            if ((curFlags & NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE) != 0U) {
                ShmStoreRelease32(&self->m_pod.cfg.shmHeader->Producer.ProducerFlags,
                                  curFlags & ~NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE);
            }
        }
    }
    processQosGuard.ReleaseNow();

    const bool wasRunning = self->m_running.exchange(false, std::memory_order_acq_rel);
    if (kernelAbortedUnexpectedly && wasRunning) {
        // NEVER invoke callbacks.asioMessage(kAsioResetRequest) synchronously on the worker thread.
        // Dispatch asynchronously on a detached notifier thread and exit ThreadEntryProc immediately.
        if (self->m_pod.cfg.onUnexpectedKernelStop != nullptr) {
            self->m_pod.cfg.onUnexpectedKernelStop(self->m_pod.cfg.unexpectedStopCtx,
                                               self->m_pod.cfg.callbacks.asioMessage);
        }
#if !defined(NUDDC_ASIO_DLL_BUILD)
        else if (self->m_pod.cfg.callbacks.asioMessage != nullptr) {
            LaunchStandaloneAsyncAsioMessage(self->m_pod.cfg.callbacks.asioMessage, kAsioResetRequest);
        }
#endif
    }

    // Clear worker TID BEFORE invoking exitFinalFn and NEVER touch `self` afterwards:
    // exitFinalFn may destroy the owning NuddcAsioDriver and call FreeLibraryAndExitThread.
    self->m_workerThreadId.store(0U, std::memory_order_release);

    if (exitFinalFn != nullptr) {
        exitFinalFn(exitFinalCtx);
    }
    return 0;
}

#if defined(_MSC_VER)
#if !defined(_DEBUG)
#pragma optimize("s", off)
#pragma optimize("t", on)
#endif
#pragma code_seg(".text$01hot")
#endif

__declspec(noinline) bool MmcssAudioThread::RunLoop() noexcept
{
    RunLoopLiveState&       st  = m_pod.liveTuning;
    NUDDC_SHM_HEADER* const shm = m_pod.cfg.shmHeader;
    int32_t doubleBufferIndex         = 0;
    bool    kernelAbortedUnexpectedly = false;

    // Pure real-time event-driven producer loop with Zero-Copy contract & SHM-lockless Dekker.
    while (m_running.load(std::memory_order_acquire)) {
        // S3 2-stage resume: while kernel is suspended (D0Exit -> SUSPENDED), park quietly
        // on hNotifyEvent using WaitForSingleObject (0 WaitForMultipleObjects imports) without
        // firing kAsioResetRequest. Stop() sets m_running=false + SetEvent(hNotifyEvent) to
        // wake immediately; D0Entry transitions SUSPENDED -> READY/OPENED/CLOSED (or ERROR)
        // after DeviceInD0==1 and signals hNotifyEvent so reset fires against live hardware.
        const uint32_t streamState = ShmLoadAcquire32(&shm->Consumer.StreamState);
        if (streamState == NUDDC_STATE_SUSPENDED) {
            const DWORD suspendWait = WaitForSingleObject(m_pod.cfg.hNotifyEvent, 100U);
            if (suspendWait == WAIT_FAILED) {
                break;
            }
            continue;
        }
        if (streamState != NUDDC_STATE_RUNNING) {
            if (m_running.load(std::memory_order_acquire)) {
                kernelAbortedUnexpectedly = true;
            }
            break;
        }

        // Keep unpinned ActiveAsioCpuIndex accurate across OS scheduler migrations
        // once per wakeup (zero extra writes when unchanged; zero cost when pinned).
        static_assert(NUDDC_DEFAULT_ASIO_CPU == NUDDC_CPU_UNCHANGED,
                      "Unpinned CPU tracking assumes NUDDC_DEFAULT_ASIO_CPU == NUDDC_CPU_UNCHANGED");
        if (st.lastRequestedCpu == NUDDC_CPU_UNCHANGED) {
            const uint32_t curCpu = GetCurrentProcessorNumber();
            if (curCpu != st.currentAppliedCpu) {
                st.currentAppliedCpu = curCpu;
                ShmStoreRelease32(&shm->Producer.ActiveAsioCpuIndex, curCpu);
            }
        }

        // Refill ring up to targetFill in asioBufferFrames increments.
        // Zero-Copy safety contract:
        //   - freeFrames uses ReadFrameIndex (DMA-completed frontier) to guarantee zero
        //     overwrites of in-flight Partial-MDL buffers.
        //   - pendingFrames uses SubmittedFrameIndex (already submitted to xHCI) so high
        //     sample rates / deep URB queues never stall refill and underrun.
        while (m_running.load(std::memory_order_acquire)) {
            const uint32_t tuningGen = ShmLoadAcquire32(&shm->Consumer.ActiveTuningGen);
            if (tuningGen == 0U || tuningGen != st.lastTuningGen) {
                SyncLiveTuningCold(tuningGen);
            }

            const uint64_t readIdx       = ShmLoadAcquire64(&shm->Consumer.ReadFrameIndex);
            const uint64_t submittedIdx  = ShmLoadAcquire64(&shm->Consumer.SubmittedFrameIndex);
            const uint64_t inUseFrames   = (m_pod.writeFrameIndex >= readIdx)
                ? (m_pod.writeFrameIndex - readIdx)
                : 0ULL;
            const uint64_t freeFrames    = (inUseFrames < static_cast<uint64_t>(m_pod.cfg.ringCapacityFrames))
                ? (static_cast<uint64_t>(m_pod.cfg.ringCapacityFrames) - inUseFrames)
                : 0ULL;
            const uint64_t pendingFrames = (m_pod.writeFrameIndex >= submittedIdx)
                ? (m_pod.writeFrameIndex - submittedIdx)
                : 0ULL;

            const bool needMore =
                (pendingFrames + static_cast<uint64_t>(m_pod.cfg.asioBufferFrames) <= static_cast<uint64_t>(st.targetFill)) &&
                (freeFrames >= static_cast<uint64_t>(m_pod.cfg.asioBufferFrames));
            if (!needMore) {
                break;
            }

            // Invoke ASIO host callback; host may call outputReady() synchronously on this thread.
            m_pod.pendingBufferIndex = doubleBufferIndex;
            m_pod.blockCommitted     = false;
            m_pod.inBufferSwitch     = true;

            if (st.callTimeInfo) {
                TimingSnapshot timing;
                ReadInterpolatedPositionInto(shm, m_pod.cfg.sampleRateHz, timing);
                m_pod.asioTime.timeInfo.flags =
                    kSystemTimeValid | kSamplePositionValid | kSampleRateValid | kSpeedValid;
                std::memcpy(&m_pod.asioTime.timeInfo.speed, &st.speedBits, sizeof(st.speedBits));
                std::memcpy(&m_pod.asioTime.timeInfo.sampleRate, &st.sampleRateBits, sizeof(st.sampleRateBits));
                AssignAsioTimeStamp(m_pod.asioTime.timeInfo.systemTime, timing.systemTimeNs);
                AssignAsioSamples(m_pod.asioTime.timeInfo.samplePosition, timing.samplePosition);
                m_pod.asioTime.timeCode.flags = 0;

                m_pod.cfg.callbacks.bufferSwitchTimeInfo(&m_pod.asioTime,
                                                     static_cast<ASIOInt32>(doubleBufferIndex),
                                                     ASIOTrue);
            } else if (m_pod.cfg.callbacks.bufferSwitch != nullptr) {
                m_pod.cfg.callbacks.bufferSwitch(static_cast<ASIOInt32>(doubleBufferIndex), ASIOTrue);
            }

            m_pod.inBufferSwitch = false;

            // If host did not invoke outputReady() during callback, commit immediately now
            // unless stop() was invoked re-entrantly during bufferSwitch().
            if (!m_pod.blockCommitted && m_running.load(std::memory_order_acquire)) {
                m_pod.blockCommitted = true;
                CommitBufferBlock(doubleBufferIndex);
            }

            doubleBufferIndex ^= 1;
        }

        if (!m_running.load(std::memory_order_acquire)) {
            break;
        }

        // Dispatch async host notifications strictly AFTER the ring is topped up to targetFill,
        // gating the cold call so steady-state wakeups skip GetTickCount64() & cold iTLB touches.
        if (st.latencyChangedPending ||
            st.tuningGenCheckPrefBuf ||
            (st.hasPrefBufCheck && m_pod.blocksDone >= st.nextPrefBufPollBlock)) {
            DispatchPostRefillNotificationsCold();
        }

        // SHM-lockless Dekker armed-wait handshake:
        //   1) Publish (st.baseProdFlags | NUDDC_PROD_FLAG_WAITING) via single-writer Release
        //      store + stack-local StoreLoad fence (0 SHM reads, 0 LOCK on SHM Page 0, 0 mfence).
        //   2) Re-check StreamState, live tuning, ReadFrameIndex, and SubmittedFrameIndex.
        //   3) Clear WAITING with a plain Release store of live st.baseProdFlags (reflects any
        //      NO_MMCSS_ACTIVE clear performed by FallbackEnrollMmcssCold during SyncLiveTuningCold).
        ShmStoreRelease32(&shm->Producer.ProducerFlags, st.baseProdFlags | NUDDC_PROD_FLAG_WAITING);
        ShmStoreLoadFenceStackLocal();

        const uint32_t postState = ShmLoadAcquire32(&shm->Consumer.StreamState);
        if (postState == NUDDC_STATE_SUSPENDED) {
            ShmStoreRelease32(&shm->Producer.ProducerFlags, st.baseProdFlags);
            const DWORD suspendWait = WaitForSingleObject(m_pod.cfg.hNotifyEvent, 100U);
            if (suspendWait == WAIT_FAILED) {
                break;
            }
            continue;
        }
        if (postState != NUDDC_STATE_RUNNING) {
            ShmStoreRelease32(&shm->Producer.ProducerFlags, st.baseProdFlags);
            if (m_running.load(std::memory_order_acquire)) {
                kernelAbortedUnexpectedly = true;
            }
            break;
        }

        // Re-sync live tuning BEFORE evaluating needNow so a concurrent URB/Queue growth
        // cannot put the worker to sleep with a stale targetFill/NotifyThreshold.
        const uint32_t postGen = ShmLoadAcquire32(&shm->Consumer.ActiveTuningGen);
        if (postGen == 0U || postGen != st.lastTuningGen) {
            SyncLiveTuningCold(postGen);
        }

        const uint64_t postRead      = ShmLoadAcquire64(&shm->Consumer.ReadFrameIndex);
        const uint64_t postSubmitted = ShmLoadAcquire64(&shm->Consumer.SubmittedFrameIndex);
        const uint64_t postInUse     = (m_pod.writeFrameIndex >= postRead)
            ? (m_pod.writeFrameIndex - postRead)
            : 0ULL;
        const uint64_t postFree      = (postInUse < static_cast<uint64_t>(m_pod.cfg.ringCapacityFrames))
            ? (static_cast<uint64_t>(m_pod.cfg.ringCapacityFrames) - postInUse)
            : 0ULL;
        const uint64_t postPending   = (m_pod.writeFrameIndex >= postSubmitted)
            ? (m_pod.writeFrameIndex - postSubmitted)
            : 0ULL;

        const bool needNow =
            (postPending <= static_cast<uint64_t>(st.lowWaterMark)) &&
            (postPending + static_cast<uint64_t>(m_pod.cfg.asioBufferFrames) <= static_cast<uint64_t>(st.targetFill)) &&
            (postFree >= static_cast<uint64_t>(m_pod.cfg.asioBufferFrames));
        if (needNow || st.latencyChangedPending || st.tuningGenCheckPrefBuf) {
            ShmStoreRelease32(&shm->Producer.ProducerFlags, st.baseProdFlags);
            continue;
        }

        if (!m_running.load(std::memory_order_acquire)) {
            ShmStoreRelease32(&shm->Producer.ProducerFlags, st.baseProdFlags);
            break;
        }

        const DWORD waitRes = WaitForSingleObject(m_pod.cfg.hNotifyEvent, st.waitTimeoutMs);
        ShmStoreRelease32(&shm->Producer.ProducerFlags, st.baseProdFlags);

        if (waitRes == WAIT_FAILED) {
            break;
        }
    }

    return kernelAbortedUnexpectedly;
}

#if defined(_MSC_VER)
#pragma code_seg()
#if !defined(_DEBUG)
#pragma optimize("t", off)
#pragma optimize("s", on)
#endif
#endif

// =========================================================================
// User-Space Page Pinning & Playback-Scoped Process QoS
// =========================================================================

bool TryPrefetchVirtualRange(const void* addr, SIZE_T bytes) noexcept
{
    if (addr == nullptr || bytes == 0U) {
        return false;
    }
    const FnPrefetchVirtualMemory pPrefetch = ResolvePrefetchVirtualMemory();
    if (pPrefetch == nullptr) {
        return false;
    }
    NuddcMemoryRangeEntry entry{};
    entry.VirtualAddress = const_cast<void*>(addr);
    entry.NumberOfBytes  = bytes;
    return pPrefetch(GetCurrentProcess(), 1U, &entry, 0U) != FALSE;
}

NUDDC_NOINLINE bool TryExpandProcessWorkingSet(SIZE_T addBytes) noexcept
{
    HANDLE hProc = GetCurrentProcess();
    const FnGetProcessWorkingSetSizeEx pGetWsEx = ResolveGetProcessWorkingSetSizeEx();
    const FnSetProcessWorkingSetSizeEx pSetWsEx = ResolveSetProcessWorkingSetSizeEx();

    SIZE_T minWs    = 0;
    SIZE_T maxWs    = 0;
    DWORD  curFlags = 0U;
    bool   haveEx   = false;
    if (pGetWsEx != nullptr && pGetWsEx(hProc, &minWs, &maxWs, &curFlags) != FALSE) {
        haveEx = true;
    } else if (GetProcessWorkingSetSize(hProc, &minWs, &maxWs) == FALSE) {
        return false;
    }

    // Clear mutually-exclusive HARDWS_MIN_DISABLE before setting HARDWS_MIN_ENABLE;
    // never set HARDWS_MAX_ENABLE so process memory growth remains unrestricted.
    const DWORD desiredFlags = (curFlags & ~kNuddcQuotaHardWsMinDisable) | kNuddcQuotaHardWsMinEnable;

    if (addBytes == 0U) {
        if (haveEx && (curFlags & kNuddcQuotaHardWsMinEnable) != 0U) {
            return true;
        }
        if (pSetWsEx != nullptr && minWs > 0U && maxWs >= minWs) {
            return pSetWsEx(hProc, minWs, maxWs, desiredFlags) != FALSE;
        }
        return true;
    }

    constexpr SIZE_T kMaxSizeT = static_cast<SIZE_T>(-1);
    if (minWs > (kMaxSizeT - addBytes)) {
        return false;
    }
    const SIZE_T newMin = minWs + addBytes;
    SIZE_T       newMax = (maxWs <= (kMaxSizeT - addBytes)) ? (maxWs + addBytes) : maxWs;
    if (newMax <= newMin) {
        constexpr SIZE_T kMinSpan = static_cast<SIZE_T>(65536U);
        newMax = (newMin <= (kMaxSizeT - kMinSpan)) ? (newMin + kMinSpan) : kMaxSizeT;
    }

    if (pSetWsEx != nullptr && pSetWsEx(hProc, newMin, newMax, desiredFlags) != FALSE) {
        return true;
    }
    return SetProcessWorkingSetSize(hProc, newMin, newMax) != FALSE;
}

NUDDC_NOINLINE bool TryVirtualLockRangeWithQuotaFallback(void* addr,
                                                         SIZE_T bytes,
                                                         SIZE_T expandStepBytes) noexcept
{
    if (addr == nullptr || bytes == 0U) {
        return false;
    }
    (void)TryPrefetchVirtualRange(addr, bytes);
    if (VirtualLock(addr, bytes) != FALSE) {
        return true;
    }
    if (GetLastError() != ERROR_WORKING_SET_QUOTA) {
        return false;
    }

    SIZE_T step = expandStepBytes;
    if (step == 0U) {
        constexpr SIZE_T kPageMask = static_cast<SIZE_T>(4095U);
        constexpr SIZE_T kHeadroom = static_cast<SIZE_T>(65536U);
        constexpr SIZE_T kMaxSizeT = static_cast<SIZE_T>(-1);
        const SIZE_T alignedBytes  = (bytes <= (kMaxSizeT - kPageMask))
            ? ((bytes + kPageMask) & ~kPageMask)
            : bytes;
        step = (alignedBytes <= (kMaxSizeT - kHeadroom))
            ? (alignedBytes + kHeadroom)
            : alignedBytes;
    }

    if (!TryExpandProcessWorkingSet(step)) {
        return false;
    }
    return VirtualLock(addr, bytes) != FALSE;
}

NUDDC_NOINLINE bool TryVirtualLockWithWsExpand(void* addr, SIZE_T bytes) noexcept
{
    return TryVirtualLockRangeWithQuotaFallback(addr, bytes, 0U);
}

PersistentVaBuffer::PersistentVaBuffer() noexcept
{
    ZeroBytesNoSimd(&m_pod, sizeof(m_pod));
}

PersistentVaBuffer::~PersistentVaBuffer() noexcept
{
    ReleaseAndFree();
}

NUDDC_NOINLINE bool PersistentVaBuffer::Acquire(size_t activeBytes) noexcept
{
    constexpr size_t kMaxSize  = static_cast<size_t>(-1);
    constexpr size_t kPageMask = static_cast<size_t>(4095U);
    if (activeBytes == 0U || activeBytes > (kMaxSize - kPageMask)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }

    // Ensure any prior VirtualLock is cleanly balanced before committing or re-locking.
    ReleaseActiveKeepVa();

    const size_t neededCommitBytes = (activeBytes + kPageMask) & ~kPageMask;
    if (m_pod.base == nullptr || m_pod.reservedBytes < neededCommitBytes) {
        const size_t reserveBytes = (neededCommitBytes <= kDefaultReserveBytes)
            ? kDefaultReserveBytes
            : neededCommitBytes;
        void* newBase = VirtualAlloc(nullptr, reserveBytes, MEM_RESERVE, PAGE_READWRITE);
        if (newBase == nullptr) {
            return false;
        }
        if (VirtualAlloc(newBase, neededCommitBytes, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
            const DWORD commitErr = GetLastError();
            (void)VirtualFree(newBase, 0U, MEM_RELEASE);
            SetLastError(commitErr);
            return false;
        }
        if (m_pod.base != nullptr) {
            (void)VirtualFree(m_pod.base, 0U, MEM_RELEASE);
        }
        m_pod.base           = newBase;
        m_pod.reservedBytes  = reserveBytes;
        m_pod.committedBytes = neededCommitBytes;
    } else if (neededCommitBytes > m_pod.committedBytes) {
        // Monotonic upward commit of delta pages inside the existing reserved VA (0 VirtualFree).
        const size_t deltaBytes = neededCommitBytes - m_pod.committedBytes;
        void* const commitStart = static_cast<uint8_t*>(m_pod.base) + m_pod.committedBytes;
        if (VirtualAlloc(commitStart, deltaBytes, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
            return false;
        }
        m_pod.committedBytes = neededCommitBytes;
    }

    m_pod.activeBytes = activeBytes;
    ZeroActive();
    m_pod.locked = TryVirtualLockWithWsExpand(m_pod.base, static_cast<SIZE_T>(m_pod.activeBytes));
    return true;
}

NUDDC_NOINLINE void PersistentVaBuffer::ZeroActive() noexcept
{
    if (m_pod.base != nullptr && m_pod.activeBytes > 0U && m_pod.activeBytes <= m_pod.committedBytes) {
        ZeroBytesNoSimd(m_pod.base, m_pod.activeBytes);
    }
}

NUDDC_NOINLINE void PersistentVaBuffer::ReleaseActiveKeepVa() noexcept
{
    if (m_pod.base != nullptr && m_pod.locked && m_pod.activeBytes > 0U) {
        (void)VirtualUnlock(m_pod.base, static_cast<SIZE_T>(m_pod.activeBytes));
    }
    m_pod.locked      = false;
    m_pod.activeBytes = 0U;
}

NUDDC_NOINLINE void PersistentVaBuffer::ReleaseAndFree() noexcept
{
    ReleaseActiveKeepVa();
    if (m_pod.base != nullptr) {
        (void)VirtualFree(m_pod.base, 0U, MEM_RELEASE);
        m_pod.base           = nullptr;
        m_pod.reservedBytes  = 0U;
        m_pod.committedBytes = 0U;
    }
}

NUDDC_NOINLINE bool FindPeHotSectionsFromImage(const void* imageBase,
                                size_t maxProbeBytes,
                                ModuleHotSections& outSections) noexcept
{
    outSections = ModuleHotSections{};
    if (imageBase == nullptr) {
        return false;
    }

    auto withinProbe = [maxProbeBytes](size_t offset, size_t size) noexcept -> bool {
        if (maxProbeBytes == 0U) {
            return true;
        }
        return (offset <= maxProbeBytes) && (size <= (maxProbeBytes - offset));
    };

    const auto* baseBytes = static_cast<const uint8_t*>(imageBase);
    if (!withinProbe(0U, sizeof(IMAGE_DOS_HEADER))) {
        return false;
    }

    WORD dosMagic = 0U;
    LONG lfAnew   = 0L;
    std::memcpy(&dosMagic, baseBytes + offsetof(IMAGE_DOS_HEADER, e_magic), sizeof(dosMagic));
    std::memcpy(&lfAnew, baseBytes + offsetof(IMAGE_DOS_HEADER, e_lfanew), sizeof(lfAnew));
    if (dosMagic != IMAGE_DOS_SIGNATURE ||
        lfAnew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) ||
        lfAnew > 0x10000L) {
        return false;
    }

    const size_t ntOff = static_cast<size_t>(lfAnew);
    if (!withinProbe(ntOff, sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) + sizeof(WORD))) {
        return false;
    }

    DWORD ntSig = 0U;
    std::memcpy(&ntSig, baseBytes + ntOff, sizeof(ntSig));
    if (ntSig != IMAGE_NT_SIGNATURE) {
        return false;
    }

    const size_t fileHdrOff = ntOff + sizeof(DWORD);
    WORD numSections = 0U;
    WORD optSizeRaw  = 0U;
    std::memcpy(&numSections,
                baseBytes + fileHdrOff + offsetof(IMAGE_FILE_HEADER, NumberOfSections),
                sizeof(numSections));
    std::memcpy(&optSizeRaw,
                baseBytes + fileHdrOff + offsetof(IMAGE_FILE_HEADER, SizeOfOptionalHeader),
                sizeof(optSizeRaw));
    if (numSections == 0U || numSections > 96U) {
        return false;
    }

    const size_t optOff  = fileHdrOff + sizeof(IMAGE_FILE_HEADER);
    const size_t optSize = static_cast<size_t>(optSizeRaw);
    if (optSize < sizeof(WORD) || !withinProbe(optOff, optSize)) {
        return false;
    }

    WORD optMagic = 0U;
    std::memcpy(&optMagic, baseBytes + optOff, sizeof(optMagic));

    static_assert(offsetof(IMAGE_OPTIONAL_HEADER32, SizeOfImage) ==
                  offsetof(IMAGE_OPTIONAL_HEADER64, SizeOfImage),
                  "PE32 and PE32+ SizeOfImage offsets must match");
    size_t minOptSize = 0U;
    if (optMagic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        minOptSize = sizeof(IMAGE_OPTIONAL_HEADER32);
    } else if (optMagic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        minOptSize = sizeof(IMAGE_OPTIONAL_HEADER64);
    } else {
        return false;
    }
    if (optSize < minOptSize) {
        return false;
    }

    DWORD sizeOfImageRaw = 0U;
    std::memcpy(&sizeOfImageRaw,
                baseBytes + optOff + offsetof(IMAGE_OPTIONAL_HEADER32, SizeOfImage),
                sizeof(sizeOfImageRaw));
    const size_t sizeOfImage = static_cast<size_t>(sizeOfImageRaw);
    if (sizeOfImage < 4096U || (maxProbeBytes != 0U && sizeOfImage > maxProbeBytes)) {
        return false;
    }

    const size_t secTableOff   = optOff + optSize;
    const size_t secTableBytes = static_cast<size_t>(numSections) * sizeof(IMAGE_SECTION_HEADER);
    if (secTableOff >= sizeOfImage || secTableBytes > (sizeOfImage - secTableOff) ||
        !withinProbe(secTableOff, secTableBytes)) {
        return false;
    }

    auto nameEquals = [](const BYTE (&secName)[IMAGE_SIZEOF_SHORT_NAME], const char* lit) noexcept -> bool {
        for (size_t k = 0U; k < IMAGE_SIZEOF_SHORT_NAME; ++k) {
            const char expected = *lit;
            if (static_cast<char>(secName[k]) != expected) {
                return false;
            }
            if (expected == '\0') {
                return true;
            }
            ++lit;
        }
        return *lit == '\0';
    };

    constexpr size_t kMaxLockableSectionBytes = 16U * 1024U * 1024U;
    ModuleCodeSpan textSpan{};
    ModuleCodeSpan rdataSpan{};
    ModuleCodeSpan dataSpan{};

    for (uint16_t i = 0U; i < numSections; ++i) {
        IMAGE_SECTION_HEADER sec{};
        std::memcpy(&sec,
                    baseBytes + secTableOff + static_cast<size_t>(i) * sizeof(IMAGE_SECTION_HEADER),
                    sizeof(sec));

        // Skip discardable sections (.reloc, INIT, etc.) and anything outside {.text, .rdata, .data}.
        if ((sec.Characteristics & IMAGE_SCN_MEM_DISCARDABLE) != 0U) {
            continue;
        }

        const bool isText  = nameEquals(sec.Name, ".text") &&
                             ((sec.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0U);
        const bool isRdata = !isText && nameEquals(sec.Name, ".rdata") &&
                             ((sec.Characteristics & IMAGE_SCN_MEM_READ) != 0U);
        const bool isData  = !isText && !isRdata && nameEquals(sec.Name, ".data") &&
                             ((sec.Characteristics & (IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE)) ==
                              (IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE));
        if (!isText && !isRdata && !isData) {
            continue;
        }

        const size_t secRva  = static_cast<size_t>(sec.VirtualAddress);
        const size_t secSize = (sec.Misc.VirtualSize != 0U)
            ? static_cast<size_t>(sec.Misc.VirtualSize)
            : static_cast<size_t>(sec.SizeOfRawData);
        if (secRva == 0U ||
            secSize == 0U ||
            secSize > kMaxLockableSectionBytes ||
            secRva >= sizeOfImage ||
            secSize > (sizeOfImage - secRva) ||
            !withinProbe(secRva, secSize)) {
            if (isText) {
                return false;
            }
            continue;
        }

        if (isText && textSpan.base == nullptr) {
            textSpan.base  = baseBytes + secRva;
            textSpan.bytes = secSize;
        } else if (isRdata && rdataSpan.base == nullptr) {
            rdataSpan.base  = baseBytes + secRva;
            rdataSpan.bytes = secSize;
        } else if (isData && dataSpan.base == nullptr) {
            dataSpan.base  = baseBytes + secRva;
            dataSpan.bytes = secSize;
        }
    }

    if (textSpan.base == nullptr || textSpan.bytes == 0U) {
        return false;
    }

    // Strict 4 KB page non-overlap guard: Windows VirtualUnlock operates at page granularity,
    // so never add a secondary span whose rounded 4 KB page range overlaps any accepted span.
    auto overlapsAnyAcceptedPage = [&outSections](const ModuleCodeSpan& cand) noexcept -> bool {
        constexpr uintptr_t kPageMask = static_cast<uintptr_t>(4095U);
        const uintptr_t candStart = reinterpret_cast<uintptr_t>(cand.base) & ~kPageMask;
        const uintptr_t candEnd   = (reinterpret_cast<uintptr_t>(cand.base) + cand.bytes - 1U) & ~kPageMask;
        for (size_t i = 0U; i < outSections.count; ++i) {
            const uintptr_t accStart = reinterpret_cast<uintptr_t>(outSections.spans[i].base) & ~kPageMask;
            const uintptr_t accEnd   = (reinterpret_cast<uintptr_t>(outSections.spans[i].base) +
                                        outSections.spans[i].bytes - 1U) & ~kPageMask;
            if (candStart <= accEnd && accStart <= candEnd) {
                return true;
            }
        }
        return false;
    };

    outSections.spans[outSections.count++] = textSpan;
    if (rdataSpan.base != nullptr && rdataSpan.bytes > 0U && !overlapsAnyAcceptedPage(rdataSpan)) {
        outSections.spans[outSections.count++] = rdataSpan;
    }
    if (dataSpan.base != nullptr && dataSpan.bytes > 0U && !overlapsAnyAcceptedPage(dataSpan)) {
        outSections.spans[outSections.count++] = dataSpan;
    }
    return true;
}

bool FindPeTextSectionFromImage(const void* imageBase,
                                size_t maxProbeBytes,
                                ModuleCodeSpan& outSpan) noexcept
{
    outSpan = ModuleCodeSpan{};
    ModuleHotSections sections{};
    if (!FindPeHotSectionsFromImage(imageBase, maxProbeBytes, sections) || sections.count == 0U) {
        return false;
    }
    outSpan = sections.spans[0];
    return true;
}

bool RefcountedCodePin::AcquireForModule(HMODULE moduleBase) noexcept
{
    if (moduleBase == nullptr) {
        return false;
    }

    AcquireSRWLockExclusive(&m_lock);
    if (m_refCount > 0U) {
        ++m_refCount;
        ReleaseSRWLockExclusive(&m_lock);
        return true;
    }

    ModuleHotSections sections{};
    if (!FindPeHotSectionsFromImage(moduleBase, 0U, sections) ||
        sections.count == 0U ||
        sections.spans[0].base == nullptr ||
        sections.spans[0].bytes == 0U) {
        ReleaseSRWLockExclusive(&m_lock);
        return false;
    }

    // Lock .text (required) first, then .rdata / .data (best-effort). Record ONLY spans
    // whose VirtualLock succeeded so Release() unlocks 100% symmetrically.
    // Note: TryVirtualLockWithWsExpand already invokes TryPrefetchVirtualRange internally.
    size_t lockedCount = 0U;
    size_t lockedBytes = 0U;
    for (size_t i = 0U; i < sections.count && lockedCount < ModuleHotSections::kMaxSpans; ++i) {
        const ModuleCodeSpan& sp = sections.spans[i];
        PreTouchReadOnlyPages(sp.base, sp.bytes);
        if (TryVirtualLockWithWsExpand(const_cast<void*>(sp.base), static_cast<SIZE_T>(sp.bytes))) {
            m_pinnedSpans[lockedCount++] = sp;
            lockedBytes += sp.bytes;
        } else if (i == 0U) {
            // Required .text lock failed: abort cleanly without leaking any lock.
            m_pinnedCount      = 0U;
            m_totalPinnedBytes = 0U;
            ReleaseSRWLockExclusive(&m_lock);
            return false;
        }
    }

    m_pinnedCount      = lockedCount;
    m_totalPinnedBytes = lockedBytes;
    m_refCount         = 1U;
    ReleaseSRWLockExclusive(&m_lock);
    return true;
}

void RefcountedCodePin::Release() noexcept
{
    AcquireSRWLockExclusive(&m_lock);
    if (m_refCount > 0U) {
        --m_refCount;
        if (m_refCount == 0U) {
            for (size_t i = 0U; i < m_pinnedCount; ++i) {
                if (m_pinnedSpans[i].base != nullptr && m_pinnedSpans[i].bytes > 0U) {
                    (void)VirtualUnlock(const_cast<void*>(m_pinnedSpans[i].base),
                                        static_cast<SIZE_T>(m_pinnedSpans[i].bytes));
                }
                m_pinnedSpans[i] = ModuleCodeSpan{};
            }
            m_pinnedCount      = 0U;
            m_totalPinnedBytes = 0U;
        }
    }
    ReleaseSRWLockExclusive(&m_lock);
}

uint32_t RefcountedCodePin::GetRefCount() const noexcept
{
    AcquireSRWLockShared(&m_lock);
    const uint32_t count = m_refCount;
    ReleaseSRWLockShared(&m_lock);
    return count;
}

bool RefcountedCodePin::IsPinned() const noexcept
{
    AcquireSRWLockShared(&m_lock);
    const bool pinned = (m_refCount > 0U && m_pinnedCount > 0U && m_totalPinnedBytes > 0U);
    ReleaseSRWLockShared(&m_lock);
    return pinned;
}

size_t RefcountedCodePin::GetPinnedBytes() const noexcept
{
    AcquireSRWLockShared(&m_lock);
    const size_t bytes = (m_refCount > 0U) ? m_totalPinnedBytes : 0U;
    ReleaseSRWLockShared(&m_lock);
    return bytes;
}

size_t RefcountedCodePin::GetPinnedSpanCount() const noexcept
{
    AcquireSRWLockShared(&m_lock);
    const size_t count = (m_refCount > 0U) ? m_pinnedCount : 0U;
    ReleaseSRWLockShared(&m_lock);
    return count;
}

ScopedRtStackLock::~ScopedRtStackLock() noexcept
{
    Unlock();
}

void ScopedRtStackLock::Unlock() noexcept
{
    if (m_base != nullptr && m_bytes > 0U) {
        (void)VirtualUnlock(m_base, static_cast<SIZE_T>(m_bytes));
    }
    m_base  = nullptr;
    m_bytes = 0U;
}

__declspec(noinline) bool ScopedRtStackLock::LockCurrentThreadStackPages(size_t targetBytes) noexcept
{
    Unlock();
    if (targetBytes == 0U) {
        return false;
    }

    constexpr size_t kPageSize    = 4096U;
    constexpr size_t kPageMask    = kPageSize - 1U;
    constexpr size_t kMaxLockSize = 64U * 1024U;
    const size_t clampedTarget = (targetBytes > kMaxLockSize) ? kMaxLockSize : targetBytes;
    const size_t alignedLen    = (clampedTarget + kPageMask) & ~kPageMask;

    // Pre-touch 32 KiB below the caller frame so guard-page expansion and initial
    // zero-page faults finish before Stage 1 / Stage 2 VirtualQuery validation.
    PreTouchWorkerStackPages();

    volatile uint8_t anchor = 0U;
    const uintptr_t anchorAddr = reinterpret_cast<uintptr_t>(&anchor);
    const uintptr_t anchorPage = anchorAddr & ~static_cast<uintptr_t>(kPageMask);

    // Stage 1 VirtualQuery: inspect committed stack region starting at anchorPage to obtain
    // StackBase (stackBase = anchorPage + mbiAnchor.RegionSize) and AllocationBase.
    // Note: VirtualQuery sets BaseAddress to the queried page and RegionSize upward to StackBase.
    MEMORY_BASIC_INFORMATION mbiAnchor{};
    if (VirtualQuery(reinterpret_cast<const void*>(anchorPage), &mbiAnchor, sizeof(mbiAnchor)) != sizeof(mbiAnchor)) {
        return false;
    }
    if (mbiAnchor.State != MEM_COMMIT ||
        (mbiAnchor.Protect & 0xFFU) != PAGE_READWRITE ||
        (mbiAnchor.Protect & PAGE_GUARD) != 0U ||
        mbiAnchor.RegionSize < kPageSize) {
        return false;
    }

    const uintptr_t allocBase  = reinterpret_cast<uintptr_t>(mbiAnchor.AllocationBase);
    const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbiAnchor.BaseAddress);
    if (mbiAnchor.RegionSize > (static_cast<size_t>(-1) - regionBase)) {
        return false;
    }
    const uintptr_t stackBase = regionBase + static_cast<uintptr_t>(mbiAnchor.RegionSize);
    if (anchorPage < regionBase || anchorPage >= stackBase || stackBase <= allocBase) {
        return false;
    }

    // Upper end includes anchorPage AND the caller frame page immediately above it
    // (anchorPage + 2 * 4096 avoids off-by-one when anchor sits near the top of anchorPage),
    // clamped strictly to StackBase.
    uintptr_t highEnd = stackBase;
    if (anchorPage <= (static_cast<uintptr_t>(-1) - (2U * kPageSize))) {
        const uintptr_t desiredHigh = anchorPage + (2U * kPageSize);
        if (desiredHigh < highEnd) {
            highEnd = desiredHigh;
        }
    }
    if (highEnd <= allocBase) {
        return false;
    }

    const size_t maxFromAlloc = static_cast<size_t>(highEnd - allocBase) & ~kPageMask;
    const size_t lockLen      = (alignedLen <= maxFromAlloc) ? alignedLen : maxFromAlloc;
    if (lockLen == 0U || highEnd < lockLen) {
        return false;
    }
    const uintptr_t lowPage = highEnd - lockLen;

    // Stage 2 VirtualQuery: query upward from lowPage to verify [lowPage .. lowPage + lockLen)
    // is a single contiguous MEM_COMMIT PAGE_READWRITE non-guard span of the same stack AllocationBase.
    MEMORY_BASIC_INFORMATION mbiLow{};
    if (VirtualQuery(reinterpret_cast<const void*>(lowPage), &mbiLow, sizeof(mbiLow)) != sizeof(mbiLow)) {
        return false;
    }
    if (mbiLow.AllocationBase != mbiAnchor.AllocationBase ||
        mbiLow.State != MEM_COMMIT ||
        (mbiLow.Protect & 0xFFU) != PAGE_READWRITE ||
        (mbiLow.Protect & PAGE_GUARD) != 0U ||
        mbiLow.RegionSize < lockLen) {
        return false;
    }
    const uintptr_t lowRegionBase = reinterpret_cast<uintptr_t>(mbiLow.BaseAddress);
    if (lowPage < lowRegionBase ||
        mbiLow.RegionSize > (static_cast<size_t>(-1) - lowRegionBase) ||
        (lowRegionBase + static_cast<uintptr_t>(mbiLow.RegionSize)) < (lowPage + lockLen)) {
        return false;
    }

    void* const lockPtr = reinterpret_cast<void*>(lowPage);
    if (!TryVirtualLockWithWsExpand(lockPtr, static_cast<SIZE_T>(lockLen))) {
        return false;
    }
    m_base  = lockPtr;
    m_bytes = lockLen;
    return true;
}

RefcountedCodePin& GetGlobalDllCodePin() noexcept
{
    return g_dllCodePin;
}

PersistentObjectAndCodePin::PersistentObjectAndCodePin() noexcept
    : PersistentObjectAndCodePin(g_dllCodePin)
{
}

PersistentObjectAndCodePin::PersistentObjectAndCodePin(RefcountedCodePin& codePin) noexcept
{
    ZeroBytesNoSimd(&m_pod, sizeof(m_pod));
    m_pod.codePin = &codePin;
}

PersistentObjectAndCodePin::~PersistentObjectAndCodePin() noexcept
{
    Release();
}

NUDDC_NOINLINE void PersistentObjectAndCodePin::Acquire(void* objAddr, size_t objBytes, HMODULE moduleBase) noexcept
{
    if (!m_pod.objLocked && objAddr != nullptr && objBytes > 0U) {
        if (TryVirtualLockWithWsExpand(objAddr, static_cast<SIZE_T>(objBytes))) {
            m_pod.objAddr   = objAddr;
            m_pod.objBytes  = objBytes;
            m_pod.objLocked = true;
        }
    }
    if (!m_pod.codePinned && m_pod.codePin != nullptr && moduleBase != nullptr) {
        m_pod.codePinned = m_pod.codePin->AcquireForModule(moduleBase);
    }
}

NUDDC_NOINLINE void PersistentObjectAndCodePin::Release() noexcept
{
    if (m_pod.objLocked) {
        if (m_pod.objAddr != nullptr && m_pod.objBytes > 0U) {
            (void)VirtualUnlock(m_pod.objAddr, static_cast<SIZE_T>(m_pod.objBytes));
        }
        m_pod.objAddr   = nullptr;
        m_pod.objBytes  = 0U;
        m_pod.objLocked = false;
    }
    if (m_pod.codePinned) {
        if (m_pod.codePin != nullptr) {
            m_pod.codePin->Release();
        }
        m_pod.codePinned = false;
    }
}

bool QueryCurrentProcessMemoryPriority(ULONG& outPriority) noexcept
{
    outPriority = 0U;
    const FnGetProcessInformation pGetProcInfo = ResolveGetProcessInformation();
    if (pGetProcInfo == nullptr) {
        return false;
    }
    NuddcMemoryPriorityInfo info{};
    if (pGetProcInfo(GetCurrentProcess(),
                     kNuddcProcessInfoClassMemoryPriority,
                     &info,
                     static_cast<DWORD>(sizeof(info))) == FALSE) {
        return false;
    }
    outPriority = info.MemoryPriority;
    return true;
}

void PlaybackProcessQosManager::Acquire() noexcept
{
    AcquireSRWLockExclusive(&m_lock);
    if (m_refCount == 0U) {
        m_powerThrottlingSet  = false;
        m_memPrioritySaved    = false;
        m_memPriorityModified = false;
        m_savedMemPriority    = kNuddcMemoryPriorityNormal;

        HANDLE hProc = GetCurrentProcess();
        const FnGetProcessInformation pGetProcInfo = ResolveGetProcessInformation();
        const FnSetProcessInformation pSetProcInfo = ResolveSetProcessInformation();

        if (pSetProcInfo != nullptr) {
            NuddcProcessPowerThrottlingState pt{};
            pt.Version     = kNuddcProcessPowerThrottlingCurVersion;
            pt.ControlMask = kNuddcProcessPowerThrottlingExecSpeed;
            pt.StateMask   = 0U; // HighQoS: prevent EcoQoS / E-Core throttling during playback
            if (pSetProcInfo(hProc,
                             kNuddcProcessInfoClassPowerThrottling,
                             &pt,
                             static_cast<DWORD>(sizeof(pt))) != FALSE) {
                m_powerThrottlingSet = true;
            }

            if (pGetProcInfo != nullptr) {
                NuddcMemoryPriorityInfo prevMem{};
                if (pGetProcInfo(hProc,
                                 kNuddcProcessInfoClassMemoryPriority,
                                 &prevMem,
                                 static_cast<DWORD>(sizeof(prevMem))) != FALSE) {
                    m_savedMemPriority = prevMem.MemoryPriority;
                    m_memPrioritySaved = true;
                }
            }
            if (!m_memPrioritySaved || m_savedMemPriority != kNuddcMemoryPriorityNormal) {
                NuddcMemoryPriorityInfo normalMem{};
                normalMem.MemoryPriority = kNuddcMemoryPriorityNormal;
                if (pSetProcInfo(hProc,
                                 kNuddcProcessInfoClassMemoryPriority,
                                 &normalMem,
                                 static_cast<DWORD>(sizeof(normalMem))) != FALSE) {
                    m_memPriorityModified = true;
                }
            }
        }
    }
    ++m_refCount;
    ReleaseSRWLockExclusive(&m_lock);
}

void PlaybackProcessQosManager::Release() noexcept
{
    AcquireSRWLockExclusive(&m_lock);
    if (m_refCount > 0U) {
        --m_refCount;
        if (m_refCount == 0U) {
            HANDLE hProc = GetCurrentProcess();
            const FnSetProcessInformation pSetProcInfo = ResolveSetProcessInformation();
            if (pSetProcInfo != nullptr) {
                if (m_memPriorityModified && m_memPrioritySaved) {
                    NuddcMemoryPriorityInfo restoreMem{};
                    restoreMem.MemoryPriority = m_savedMemPriority;
                    (void)pSetProcInfo(hProc,
                                       kNuddcProcessInfoClassMemoryPriority,
                                       &restoreMem,
                                       static_cast<DWORD>(sizeof(restoreMem)));
                }
                if (m_powerThrottlingSet) {
                    NuddcProcessPowerThrottlingState resetPt{};
                    resetPt.Version     = kNuddcProcessPowerThrottlingCurVersion;
                    resetPt.ControlMask = 0U;
                    resetPt.StateMask   = 0U; // Return power throttling policy to OS default
                    (void)pSetProcInfo(hProc,
                                       kNuddcProcessInfoClassPowerThrottling,
                                       &resetPt,
                                       static_cast<DWORD>(sizeof(resetPt)));
                }
            }
            m_powerThrottlingSet  = false;
            m_memPrioritySaved    = false;
            m_memPriorityModified = false;
            m_savedMemPriority    = kNuddcMemoryPriorityNormal;
        }
    }
    ReleaseSRWLockExclusive(&m_lock);
}

uint32_t PlaybackProcessQosManager::GetRefCount() const noexcept
{
    AcquireSRWLockShared(&m_lock);
    const uint32_t count = m_refCount;
    ReleaseSRWLockShared(&m_lock);
    return count;
}

PlaybackProcessQosManager& GetGlobalPlaybackProcessQos() noexcept
{
    return g_playbackProcessQos;
}

#if defined(_MSC_VER) && !defined(_DEBUG)
#pragma optimize("", on)
#endif

} // namespace nuddc::asio
