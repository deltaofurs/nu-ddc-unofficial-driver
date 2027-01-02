// SPDX-License-Identifier: GPL-3.0-only
// WATERFALL NU-DDC Minimal ASIO 2.2 Driver
// IASIO 21-method COM driver class (PCM 44.1..384 kHz, ASIOSTInt32LSB, v2 DSD hooks).

#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <unknwn.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <type_traits>

#include "nuddc_abi.h"
#include "interleave_simd.h"
#include "mmcss_thread.h"

#pragma warning(push)
#pragma warning(disable : 4100 4201 4996)
#include "iasiodrv.h"
#pragma warning(pop)

namespace nuddc::asio {

// Strict upper bound (1,048,576 UTF-16 code units = 2 MiB) on cfgmgr32 Multi-SZ
// device interface lists to prevent unbounded HeapAlloc from malformed PnP state.
inline constexpr ULONG kCmMaxListChars = 1048576UL;

// [RT6-1] Zero-DLL QueryDosDeviceW device discovery constants & pure 2-pass scanner.
inline constexpr wchar_t kNuddcDosDeviceGuidSuffix[] = L"#{6e3d7a41-9b12-4f8c-a310-20b130660001}";
inline constexpr wchar_t kNuddcPriorityVidPid[]      = L"VID_20B1&PID_3066";

inline constexpr bool IsNuddcAccessConflictError(DWORD err) noexcept
{
    return (err == ERROR_SHARING_VIOLATION) ||
           (err == ERROR_BUSY) ||
           (err == ERROR_ACCESS_DENIED);
}

inline NUDDC_NOINLINE bool ContainsAsciiCaseInsensitiveN(const wchar_t* haystack,
                                                         size_t haystackLen,
                                                         const wchar_t* needle) noexcept
{
    if (haystack == nullptr || needle == nullptr || needle[0] == L'\0') {
        return false;
    }
    size_t needleLen = 0U;
    while (needle[needleLen] != L'\0') {
        ++needleLen;
    }
    if (needleLen == 0U || needleLen > haystackLen) {
        return false;
    }
    const size_t limit = haystackLen - needleLen;
    for (size_t i = 0U; i <= limit; ++i) {
        bool match = true;
        for (size_t j = 0U; j < needleLen; ++j) {
            wchar_t a = haystack[i + j];
            wchar_t b = needle[j];
            if (a >= L'A' && a <= L'Z') { a = static_cast<wchar_t>(a + (L'a' - L'A')); }
            if (b >= L'A' && b <= L'Z') { b = static_cast<wchar_t>(b + (L'a' - L'A')); }
            if (a != b) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

// Pure 2-pass scanner over a QueryDosDeviceW(nullptr, ...) double-NUL-terminated buffer:
//   Pass 0: entries matching BOTH GUID suffix and priority VID_20B1&PID_3066
//   Pass 1: remaining entries matching GUID suffix (fallback)
// Invokes onCandidate(entryPtr, entryLen) for each candidate; stops early if callback returns true.
// Strictly bounded by writtenChars <= bufCap; never reads past writtenChars.
template <typename CallbackFn>
inline bool ForEachNuddcDosDeviceInQueryBuffer(const wchar_t* dosBuf,
                                               size_t writtenChars,
                                               size_t bufCap,
                                               CallbackFn&& onCandidate) noexcept
{
    if (dosBuf == nullptr || bufCap == 0U || writtenChars == 0U) {
        return false;
    }
    const size_t limit = (writtenChars <= bufCap) ? writtenChars : bufCap;
    for (int pass = 0; pass < 2; ++pass) {
        size_t pos = 0U;
        while (pos < limit) {
            if (dosBuf[pos] == L'\0') {
                break;
            }
            size_t end = pos;
            while (end < limit && dosBuf[end] != L'\0') {
                ++end;
            }
            if (end >= limit) {
                // Reject unterminated trailing entry safely.
                break;
            }
            const size_t entryLen = end - pos;
            const wchar_t* entry  = dosBuf + pos;
            pos = end + 1U;

            if (entryLen == 0U ||
                !ContainsAsciiCaseInsensitiveN(entry, entryLen, kNuddcDosDeviceGuidSuffix)) {
                continue;
            }
            const bool isPriority =
                ContainsAsciiCaseInsensitiveN(entry, entryLen, kNuddcPriorityVidPid);
            if ((pass == 0 && !isPriority) || (pass == 1 && isPriority)) {
                continue;
            }
            if (onCandidate(entry, entryLen)) {
                return true;
            }
        }
    }
    return false;
}

// Testable convenience selector: returns the Nth (0-indexed) prioritized "\\?\" device path.
inline bool SelectNuddcDosDeviceFromQueryBuffer(const wchar_t* dosBuf,
                                                size_t writtenChars,
                                                size_t bufCap,
                                                size_t targetIndex,
                                                wchar_t* outPath,
                                                size_t outPathCap) noexcept
{
    if (outPath != nullptr && outPathCap > 0U) {
        outPath[0] = L'\0';
    }
    if (outPath == nullptr || outPathCap < 6U) {
        return false;
    }
    size_t seen = 0U;
    return ForEachNuddcDosDeviceInQueryBuffer(
        dosBuf, writtenChars, bufCap,
        [&](const wchar_t* entry, size_t entryLen) noexcept -> bool {
            if (seen == targetIndex) {
                if (4U + entryLen >= outPathCap) {
                    return false;
                }
                outPath[0] = L'\\';
                outPath[1] = L'\\';
                outPath[2] = L'?';
                outPath[3] = L'\\';
                std::wmemcpy(outPath + 4U, entry, entryLen);
                outPath[4U + entryLen] = L'\0';
                return true;
            }
            ++seen;
            return false;
        });
}

// Pure Multi-SZ device interface selector (bounded strictly by multiSzChars <= kCmMaxListChars).
// Selects the first NUL-terminated non-empty entry that fits in outPath[0..outPathCap-1].
// Rejects null pointers, empty lists, malformed unterminated buffers, oversized lists, and
// entries that do not fit in outPathCap.
inline bool SelectFirstDeviceInterfaceFromMultiSz(const wchar_t* multiSz,
                                                  size_t multiSzChars,
                                                  wchar_t* outPath,
                                                  size_t outPathCap) noexcept
{
    if (outPath != nullptr && outPathCap > 0U) {
        outPath[0] = L'\0';
    }
    if (multiSz == nullptr ||
        multiSzChars == 0U ||
        multiSzChars > static_cast<size_t>(kCmMaxListChars) ||
        outPath == nullptr ||
        outPathCap < 2U) {
        return false;
    }

    size_t pos = 0U;
    while (pos < multiSzChars) {
        if (multiSz[pos] == L'\0') {
            return false;
        }
        size_t end = pos;
        while (end < multiSzChars && multiSz[end] != L'\0') {
            ++end;
        }
        if (end >= multiSzChars) {
            return false;
        }
        const size_t entryLen = end - pos;
        if (entryLen > 0U && entryLen < outPathCap) {
            std::wmemcpy(outPath, multiSz + pos, entryLen);
            outPath[entryLen] = L'\0';
            return true;
        }
        pos = end + 1U;
    }
    return false;
}

// Dedicated private OS page allocator (zero CRT / zero MSVCP140) so NuddcAsioDriver
// is strictly 4096B page-aligned (satisfying alignas(64) on both x64 and x86) AND
// isolated on its own OS page(s) so VirtualLock/VirtualUnlock on `this` can never
// collide with unrelated host heap allocations or another COM driver instance.
inline void* AllocAlignedHeap(size_t size, size_t alignment) noexcept
{
    if (size == 0U || alignment > 4096U) {
        return nullptr;
    }
    return VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}

inline void FreeAlignedHeap(void* ptr) noexcept
{
    if (ptr != nullptr) {
        (void)VirtualFree(ptr, 0U, MEM_RELEASE);
    }
}

// Pure cold recovery policy shared by NuddcAsioDriver::EnumerateOpenAndQueryCaps()
// and unit tests. Guarantees 0 handle leak on any failure (including QueryCaps() failure).
template <typename EnumFn, typename OpenFn, typename ResetFn, typename CapsFn, typename SetOpenErrFn>
inline bool EnumerateOpenAndQueryCapsCore(EnumFn&& enumerateDevicePath,
                                          OpenFn&& openDeviceHandle,
                                          ResetFn&& resetHandleExclusive,
                                          CapsFn&& queryCaps,
                                          SetOpenErrFn&& onPreOpenError) noexcept
{
    HANDLE hOpened = INVALID_HANDLE_VALUE;
    DWORD  openErr = ERROR_SUCCESS;
    if (!enumerateDevicePath(hOpened, openErr)) {
        resetHandleExclusive(INVALID_HANDLE_VALUE, true);
        return false;
    }
    if (hOpened != INVALID_HANDLE_VALUE) {
        resetHandleExclusive(hOpened, false);
    } else if (openErr != ERROR_SUCCESS) {
        onPreOpenError(openErr);
        resetHandleExclusive(INVALID_HANDLE_VALUE, true);
        return false;
    } else if (!openDeviceHandle()) {
        resetHandleExclusive(INVALID_HANDLE_VALUE, true);
        return false;
    }
    if (!queryCaps()) {
        resetHandleExclusive(INVALID_HANDLE_VALUE, true);
        return false;
    }
    return true;
}

// Fast path: reopen cached device path; ONLY when that fails, fall back to re-enumeration + QueryCaps.
template <typename OpenFn, typename ReenumFn>
inline bool ReopenOrFallbackReenumerate(OpenFn&& openCachedHandle,
                                        ReenumFn&& enumerateOpenAndQueryCaps) noexcept
{
    if (openCachedHandle()) {
        return true;
    }
    return enumerateOpenAndQueryCaps();
}

inline constexpr uint32_t ComputeUsbQueueFramesForTuning(uint32_t sampleRateHz,
                                                         uint32_t urbMs,
                                                         uint32_t queueCount) noexcept
{
    return static_cast<uint32_t>(
        (static_cast<uint64_t>(urbMs) *
         static_cast<uint64_t>(queueCount) *
         static_cast<uint64_t>(sampleRateHz)) / 1000ULL);
}

struct AsioOutputLatencyInfo {
    uint32_t outputLatencyFrames  = 0U;
    uint32_t internalBufferFrames = 0U;
};

// Computes Steinberg ASIO 2.2/2.3 getLatencies() outputLatency (buffer-start to DAC)
// and kAsioGetInternalBufferSamples (buffering beyond the host double buffer included
// in getLatencies()). RunLoop() strictly gates bufferSwitch() on
// pendingFrames <= wm.targetFill - bufFrames and commits immediately on outputReady()
// / callback return (zero 1-block latch delay per asio.h:616-625, 1066-1100).
inline AsioOutputLatencyInfo ComputeAsioOutputLatencyInfo(uint32_t bufFrames,
                                                          uint32_t urbMs,
                                                          uint32_t rateHz,
                                                          uint32_t ringCap,
                                                          uint32_t queueCount,
                                                          uint32_t batchMult,
                                                          uint32_t lockDelaySamples) noexcept
{
    const RingWatermarks wm = ComputeRingWatermarks(
        bufFrames, urbMs, rateHz, ringCap, queueCount, batchMult);
    const uint32_t ringLatency = (wm.targetFill > bufFrames)
        ? (wm.targetFill - bufFrames)
        : 0U;
    const uint32_t extraRing = (ringLatency > bufFrames)
        ? (ringLatency - bufFrames)
        : 0U;
    const uint32_t usbFrames = ComputeUsbQueueFramesForTuning(rateHz, urbMs, queueCount);

    AsioOutputLatencyInfo out{};
    out.outputLatencyFrames  = ringLatency + usbFrames + lockDelaySamples;
    out.internalBufferFrames = extraRing + usbFrames + lockDelaySamples;
    return out;
}

// Computes ASIO start() preroll frames (aligned down to 8-frame boundary, capped to
// ringCapacityFrames/2) and optional NotifyThreshold lowWaterMark for the given tuning.
NUDDC_FORCEINLINE uint32_t ComputeAsioPrerollFrames(uint32_t asioBufferFrames,
                                                    uint32_t activeUrbMs,
                                                    uint32_t sampleRateHz,
                                                    uint32_t ringCapacityFrames,
                                                    uint32_t activeQueueCount,
                                                    uint32_t batchMultiplier,
                                                    uint32_t* outLowWaterMark = nullptr) noexcept
{
    const RingWatermarks wm = ComputeRingWatermarks(asioBufferFrames,
                                                    activeUrbMs,
                                                    sampleRateHz,
                                                    ringCapacityFrames,
                                                    activeQueueCount,
                                                    batchMultiplier);
    if (outLowWaterMark != nullptr) {
        *outLowWaterMark = wm.lowWaterMark;
    }
    const uint32_t queueFrames = static_cast<uint32_t>(
        (static_cast<uint64_t>(activeUrbMs) *
         static_cast<uint64_t>(activeQueueCount) *
         static_cast<uint64_t>(sampleRateHz) + 999ULL) / 1000ULL) + 8U;
    const uint32_t desiredPreroll =
        ((std::max)(wm.targetFill, queueFrames + wm.lowWaterMark) + 7U) & ~7U;
    const uint32_t halfRing   = (ringCapacityFrames / 2U) & ~7U;
    const uint32_t maxPreroll = (ringCapacityFrames > asioBufferFrames * 2U)
        ? halfRing
        : (std::min)(asioBufferFrames & ~7U, halfRing);
    return (std::min)(desiredPreroll, maxPreroll);
}

#if !defined(NUDDC_ASIO_DLL_BUILD)
struct AsioStartPrimeParams {
    uint32_t urbMs      = 16U;
    uint32_t queueCount = 3U;
    uint32_t batchMult  = 1U;
    uint32_t simdMode   = NUDDC_SIMD_SSE2_NT;

    bool operator==(const AsioStartPrimeParams& o) const noexcept
    {
        return urbMs == o.urbMs &&
               queueCount == o.queueCount &&
               batchMult == o.batchMult &&
               simdMode == o.simdMode;
    }

    bool operator!=(const AsioStartPrimeParams& o) const noexcept
    {
        return !(*this == o);
    }
};

// Pure ERROR_BUSY retry loop with mid-wait tuning/SIMD re-priming (unit-test mirror
// of NuddcAsioDriver::start(); excluded from DLL builds to avoid template closure bloat).
template <typename WaitRetryFn, typename RefreshFn, typename PrimeFn, typename ResetNotifyFn, typename IssueStartFn>
inline bool StartKernelStreamWithBusyReprimeCore(uint32_t maxRetries,
                                                 AsioStartPrimeParams& curParams,
                                                 uint32_t& outPrerollFrames,
                                                 DWORD& outLastError,
                                                 WaitRetryFn&& waitBeforeRetry,
                                                 RefreshFn&& refreshParams,
                                                 PrimeFn&& primeRing,
                                                 ResetNotifyFn&& resetNotifyEvent,
                                                 IssueStartFn&& issueStartIoctl) noexcept
{
    outLastError     = ERROR_SUCCESS;
    outPrerollFrames = primeRing(curParams);

    for (uint32_t attempt = 0U; attempt <= maxRetries; ++attempt) {
        if (!waitBeforeRetry(attempt)) {
            outLastError = ERROR_OPERATION_ABORTED;
            return false;
        }
        if (attempt > 0U) {
            AsioStartPrimeParams nextParams = curParams;
            refreshParams(nextParams);
            if (nextParams != curParams) {
                curParams        = nextParams;
                outPrerollFrames = primeRing(curParams);
            }
        }

        resetNotifyEvent();
        DWORD err = ERROR_SUCCESS;
        if (issueStartIoctl(err)) {
            outLastError = ERROR_SUCCESS;
            return true;
        }
        outLastError = err;
        if (err != ERROR_BUSY) {
            return false;
        }
    }
    return false;
}
#endif // !defined(NUDDC_ASIO_DLL_BUILD)

inline NUDDC_NOINLINE bool ArmPrefBufRegNotifyKey(HKEY& hRegKey,
                                                  HANDLE hRegEvent,
                                                  const wchar_t* regSubKey) noexcept
{
    if (hRegEvent == nullptr || regSubKey == nullptr || regSubKey[0] == L'\0') {
        return false;
    }
    if (hRegKey == nullptr) {
        LSTATUS openSt = RegOpenKeyExW(HKEY_CURRENT_USER,
                                       regSubKey,
                                       0,
                                       KEY_NOTIFY | KEY_QUERY_VALUE,
                                       &hRegKey);
        if (openSt == ERROR_FILE_NOT_FOUND) {
            openSt = RegCreateKeyExW(HKEY_CURRENT_USER,
                                     regSubKey,
                                     0,
                                     nullptr,
                                     REG_OPTION_NON_VOLATILE,
                                     KEY_NOTIFY | KEY_QUERY_VALUE,
                                     nullptr,
                                     &hRegKey,
                                     nullptr);
        }
        if (openSt != ERROR_SUCCESS) {
            hRegKey = nullptr;
            return false;
        }
    }
    if (RegNotifyChangeKeyValue(hRegKey,
                                FALSE,
                                REG_NOTIFY_CHANGE_LAST_SET,
                                hRegEvent,
                                TRUE) != ERROR_SUCCESS) {
        RegCloseKey(hRegKey);
        hRegKey = nullptr;
        return false;
    }
    return true;
}

constexpr bool ShouldExpirePrefBufGrace(bool panelGraceActive,
                                        bool waitedFullGrace,
                                        DWORD waitRes,
                                        uint64_t elapsedMs,
                                        uint64_t postExitWatchMs) noexcept
{
    return panelGraceActive &&
           ((waitRes == WAIT_TIMEOUT && waitedFullGrace) ||
            (elapsedMs >= postExitWatchMs));
}

#if !defined(NUDDC_ASIO_DLL_BUILD)
struct PrefBufRegWatcherConfig {
    using CheckChangeFn = bool(*)(void* ctx, uint64_t expectedBufGen) noexcept;

    const wchar_t*               regSubKey;
    HANDLE                       hProcess;
    HANDLE                       hCancelEvent;
    HANDLE                       hArmedEvent;
    const std::atomic<uint64_t>* bufferGen;
    uint64_t                     expectedBufGen;
    std::atomic<bool>*           panelProcessActive;
    std::atomic<bool>*           playbackWatchActive;
    uint64_t                     postExitWatchMs;
    CheckChangeFn                checkChange;
    void*                        checkCtx;
    uint32_t*                    outWakeups;
};

// Unit-test harness mirroring NuddcAsioDriver::PanelWatcherThreadProc() against isolated
// HKCU subkeys (excluded from DLL builds so PanelWatcherThreadProc compiles directly onto
// driver state with zero wrapper/struct overhead).
// Takes ownership of cfg.hProcess (closes it before returning).
inline void RunPrefBufRegWatcher(const PrefBufRegWatcherConfig& cfg) noexcept
{
    HANDLE     hProcess         = cfg.hProcess;
    const bool startedWithPanel = (hProcess != nullptr);
    bool       panelActiveOwned = startedWithPanel && (cfg.panelProcessActive != nullptr);
    HKEY       hRegKey          = nullptr;
    HANDLE     hRegEvent        = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    bool     regArmed         = ArmPrefBufRegNotifyKey(hRegKey, hRegEvent, cfg.regSubKey);
    bool     panelGraceActive = false;
    bool     graceTimedOut    = false;
    uint64_t exitTick         = 0ULL;

    bool shouldRun = (cfg.hCancelEvent != nullptr) &&
                     (cfg.bufferGen != nullptr) &&
                     (cfg.checkChange != nullptr) &&
                     (cfg.bufferGen->load(std::memory_order_acquire) == cfg.expectedBufGen);
    // Pure-playback mode: never fall back to polling if HKCU watch could not be armed.
    if (shouldRun && !startedWithPanel && !regArmed) {
        shouldRun = false;
    }

    // R4: Run one initial check AFTER arming and BEFORE signaling hArmedEvent so
    // PreferredBufferFrames edits made between createBuffers() and start() are never missed.
    if (shouldRun && cfg.checkChange(cfg.checkCtx, cfg.expectedBufGen)) {
        shouldRun = false;
    }

    // Clear panelProcessActive BEFORE signaling hArmedEvent on early exit so an immediate
    // start() after controlPanel() cannot observe stale panelProcessActive==true.
    if (!shouldRun && panelActiveOwned) {
        panelActiveOwned = false;
        cfg.panelProcessActive->store(false, std::memory_order_seq_cst);
    }

    // R1: Signal hArmedEvent after initial arm + check (and on every early exit).
    if (cfg.hArmedEvent != nullptr) {
        SetEvent(cfg.hArmedEvent);
    }

    while (shouldRun) {
        if (cfg.bufferGen->load(std::memory_order_acquire) != cfg.expectedBufGen) {
            break;
        }

        // R3: Zero periodic polling whenever regArmed == true:
        //   - Panel process alive -> INFINITE
        //   - Panel exited (grace) -> exact remainingMs until postExitWatchMs
        //   - Pure-playback mode   -> INFINITE
        DWORD waitTimeoutMs = INFINITE;
        if (panelGraceActive) {
            const uint64_t elapsedMs = GetTickCount64() - exitTick;
            if (ShouldExpirePrefBufGrace(true, graceTimedOut, WAIT_TIMEOUT, elapsedMs, cfg.postExitWatchMs)) {
                panelGraceActive = false;
                graceTimedOut    = false;
                if (panelActiveOwned) {
                    panelActiveOwned = false;
                    cfg.panelProcessActive->store(false, std::memory_order_seq_cst);
                }
                if (cfg.playbackWatchActive == nullptr ||
                    !cfg.playbackWatchActive->load(std::memory_order_seq_cst) ||
                    !regArmed) {
                    break;
                }
            } else {
                const uint64_t remainingMs = cfg.postExitWatchMs - elapsedMs;
                if (regArmed) {
                    waitTimeoutMs = (remainingMs >= static_cast<uint64_t>(INFINITE))
                        ? (INFINITE - 1U)
                        : static_cast<DWORD>(remainingMs);
                } else {
                    waitTimeoutMs = (remainingMs < 1000ULL)
                        ? static_cast<DWORD>(remainingMs)
                        : 1000U;
                }
            }
        } else if (!regArmed) {
            if (hProcess == nullptr) {
                break;
            }
            waitTimeoutMs = 1000U;
        }

        HANDLE waitHandles[3] = { cfg.hCancelEvent, nullptr, nullptr };
        DWORD  handleCount    = 1U;
        DWORD  procIdx        = 0xFFFFFFFFU;
        DWORD  regIdx         = 0xFFFFFFFFU;

        if (hProcess != nullptr) {
            procIdx = handleCount;
            waitHandles[handleCount++] = hProcess;
        }
        if (regArmed && hRegEvent != nullptr) {
            regIdx = handleCount;
            waitHandles[handleCount++] = hRegEvent;
        }

        // Snapshot whether THIS wait covered the full remaining grace period BEFORE waiting,
        // so a 1 s !regArmed retry recovering regArmed->true cannot truncate the 120 s grace.
        const bool waitedFullGrace =
            panelGraceActive && regArmed && (waitTimeoutMs < (INFINITE - 1U));

        const DWORD waitRes = WaitForMultipleObjects(handleCount, waitHandles, FALSE, waitTimeoutMs);
        if (waitRes == WAIT_OBJECT_0 || waitRes == WAIT_FAILED) {
            break;
        }
        if (cfg.outWakeups != nullptr) {
            *cfg.outWakeups += 1U;
        }

        graceTimedOut = (waitRes == WAIT_TIMEOUT && waitedFullGrace);

        if (procIdx != 0xFFFFFFFFU && waitRes == (WAIT_OBJECT_0 + procIdx)) {
            CloseHandle(hProcess);
            hProcess         = nullptr;
            panelGraceActive = true;
            graceTimedOut    = false;
            exitTick         = GetTickCount64();
        }
        if ((regIdx != 0xFFFFFFFFU && waitRes == (WAIT_OBJECT_0 + regIdx)) || !regArmed) {
            regArmed = ArmPrefBufRegNotifyKey(hRegKey, hRegEvent, cfg.regSubKey);
        }

        if (cfg.checkChange(cfg.checkCtx, cfg.expectedBufGen)) {
            break;
        }
    }

    // R5: Clear panelProcessActive on ALL exit paths when startedWithPanel.
    if (panelActiveOwned) {
        panelActiveOwned = false;
        cfg.panelProcessActive->store(false, std::memory_order_seq_cst);
    }

    if (hRegKey != nullptr) {
        RegCloseKey(hRegKey);
    }
    if (hRegEvent != nullptr) {
        CloseHandle(hRegEvent);
    }
    if (hProcess != nullptr) {
        CloseHandle(hProcess);
    }
}
#endif // !defined(NUDDC_ASIO_DLL_BUILD)

// Extracts the parent working directory for IASIO::controlPanel() CreateProcessW,
// preserving the trailing backslash on drive-root paths (e.g. "C:\NuddcPanel.exe" -> "C:\",
// "\\?\C:\NuddcPanel.exe" -> "\\?\C:\"). Pure scalar scan (zero UCRT wcsrchr pull-in).
inline void ExtractControlPanelWorkDir(const wchar_t* panelPath,
                                       wchar_t* outDir,
                                       size_t outCap) noexcept
{
    if (outDir == nullptr || outCap == 0U) {
        return;
    }
    outDir[0] = L'\0';
    if (panelPath == nullptr) {
        return;
    }
    const wchar_t* lastSlash = nullptr;
    for (const wchar_t* p = panelPath; *p != L'\0'; ++p) {
        if (*p == L'\\') {
            lastSlash = p;
        }
    }
    if (lastSlash != nullptr) {
        size_t dirLen = static_cast<size_t>(lastSlash - panelPath);
        if ((dirLen == 2U && panelPath[1] == L':') ||
            (dirLen == 6U &&
             panelPath[0] == L'\\' && panelPath[1] == L'\\' &&
             panelPath[2] == L'?' && panelPath[3] == L'\\' &&
             panelPath[5] == L':')) {
            ++dirLen;
        }
        if (dirLen > 0U && dirLen < outCap) {
            std::wmemcpy(outDir, panelPath, dirLen);
            outDir[dirLen] = L'\0';
        }
    }
}

// Thin COM implementation of Steinberg IASIO (21 methods + IUnknown 3 methods).
// Inheriting directly from Steinberg's `IASIO` (common/iasiodrv.h) and building with MSVC
// guarantees exact vtable layout and calling convention compatibility on both x64 and Win32/x86
// (IUnknown = __stdcall, IASIO = MSVC __thiscall on x86).
#pragma warning(push)
#pragma warning(disable : 4324) // structure padded due to alignas(64) cache-line isolation
class NuddcAsioDriver final : public IASIO {
public:
    NuddcAsioDriver() noexcept;
    ~NuddcAsioDriver() noexcept;

    NuddcAsioDriver(const NuddcAsioDriver&) = delete;
    NuddcAsioDriver& operator=(const NuddcAsioDriver&) = delete;

    // -------------------------------------------------------------------------
    // IUnknown (3 methods, STDMETHODCALLTYPE / __stdcall on x86)
    // -------------------------------------------------------------------------
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, _COM_Outptr_ void** ppvObject) override;
    ULONG   STDMETHODCALLTYPE AddRef() override;
    ULONG   STDMETHODCALLTYPE Release() override;

    // -------------------------------------------------------------------------
    // IASIO (21 methods, exact Steinberg ASIO SDK 2.3.5 signatures)
    // -------------------------------------------------------------------------
    ASIOBool  init(void* sysHandle) override;
    void      getDriverName(char* name) override;
    ASIOInt32 getDriverVersion() override;
    void      getErrorMessage(char* string) override;
    ASIOError start() override;
    ASIOError stop() override;
    ASIOError getChannels(ASIOInt32* numInputChannels, ASIOInt32* numOutputChannels) override;
    ASIOError getLatencies(ASIOInt32* inputLatency, ASIOInt32* outputLatency) override;
    ASIOError getBufferSize(ASIOInt32* minSize,
                            ASIOInt32* maxSize,
                            ASIOInt32* preferredSize,
                            ASIOInt32* granularity) override;
    ASIOError canSampleRate(ASIOSampleRate sampleRate) override;
    ASIOError getSampleRate(ASIOSampleRate* sampleRate) override;
    ASIOError setSampleRate(ASIOSampleRate sampleRate) override;
    ASIOError getClockSources(ASIOClockSource* clocks, ASIOInt32* numSources) override;
    ASIOError setClockSource(ASIOInt32 reference) override;
    ASIOError getSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp) override;
    ASIOError getChannelInfo(ASIOChannelInfo* info) override;
    ASIOError createBuffers(ASIOBufferInfo* bufferInfos,
                            ASIOInt32 numChannels,
                            ASIOInt32 bufferSize,
                            ASIOCallbacks* callbacks) override;
    ASIOError disposeBuffers() override;
    ASIOError controlPanel() override;
    ASIOError future(ASIOInt32 selector, void* opt) override;
    ASIOError outputReady() override;

private:
    using AsioMessageFn = decltype(ASIOCallbacks::asioMessage);

    static void  OnUnexpectedKernelStopThunk(void* ctx, AsioMessageFn asioMessage) noexcept;
    static void  OnLatenciesChangedThunk(void* ctx, AsioMessageFn asioMessage) noexcept;
    static DWORD WINAPI ResetNotifierThreadProc(LPVOID param) noexcept;
    static DWORD WINAPI LatencyNotifierThreadProc(LPVOID param) noexcept;
    static DWORD WINAPI BufferResetNotifierThreadProc(LPVOID param) noexcept;
    static DWORD WINAPI PanelWatcherThreadProc(LPVOID param) noexcept;
    static void  DeferredDestroyTrampoline(void* ctx) noexcept;

    bool      TryAddRef() noexcept;
    bool      SpawnDetachedNotifierThread(LPTHREAD_START_ROUTINE threadProc,
                                          uint64_t expectedGen,
                                          AsioMessageFn asioMsg) noexcept;
    void      LaunchAsyncResetNotifier(AsioMessageFn asioMessage) noexcept;
    void      LaunchAsyncLatenciesChangedNotifier(AsioMessageFn asioMessage) noexcept;
    void      LaunchAsyncBufferResetNotifier(AsioMessageFn asioMessage,
                                             uint64_t expectedBufGen) noexcept;
    bool      CheckAndNotifyPreferredBufferChange(uint64_t expectedBufGen) noexcept;
    void      StartPanelWatcherLocked(HANDLE hProcess, uint64_t expectedBufGen) noexcept;
    void      StopPanelWatcherLocked() noexcept;
    void      ReleasePlaybackWatchLocked() noexcept;
    bool      ProbeAndOpenNuddcDosDevice(HANDLE& outOpenedHandle, DWORD& outOpenErr) noexcept;
    bool      EnumerateDevicePath(HANDLE& outOpenedHandle, DWORD& outOpenErr) noexcept;
    NUDDC_NOINLINE bool EnumerateOpenAndQueryCaps() noexcept;
    bool      OpenDeviceHandle() noexcept;
    NUDDC_NOINLINE void ResetDeviceHandleExclusive(HANDLE newHandle, bool clearPath) noexcept;
    void      CloseDeviceHandle() noexcept;
    void      UnlockShmLocked() noexcept;
    void      EnsureShmActiveRangeLocked(size_t desiredBytes) noexcept;
    void      CloseNotifyEvent() noexcept;
    void      CloseEvents() noexcept;
    void      FreeDoubleBuffers(bool releaseBackingVa) noexcept;
    void      StopKernelStreamBestEffort() noexcept;
    void      ResetStreamStateLocked() noexcept;
    void      ReleaseStreamAndReopenHandle() noexcept;
    void      Shutdown() noexcept;
    void      SignalPendingIoCancel() noexcept;
    NUDDC_NOINLINE bool IsOnWorkerThreadCold() const noexcept;
    NUDDC_NOINLINE bool HasActiveStreamOrWorker() const noexcept;
    NUDDC_NOINLINE bool EnsureIoCancelEventLocked() noexcept;
    NUDDC_NOINLINE ASIOError AbortStartLocked(bool stopKernel,
                                              bool setReapply,
                                              ASIOError code,
                                              const char* msg) noexcept;
    ASIOError FailCreateBuffersReleaseStream(ASIOError code, const char* msg) noexcept;

    bool      QueryCaps() noexcept;
    bool      QueryStatsBestEffortLocked(NUDDC_STATS_OUT& outStats) const noexcept;
    bool      QueryStatsBestEffort(NUDDC_STATS_OUT& outStats) const noexcept;
    void      ApplyStatsTuningToCache(const NUDDC_STATS_OUT& stats,
                                      uint32_t sampleRateHz,
                                      uint32_t* outUrbMs = nullptr,
                                      uint32_t* outQueueCount = nullptr) noexcept;
    bool      SyncCachedTuningFromStats(uint32_t sampleRateHz,
                                        bool clampCachedOnFailure,
                                        uint32_t* outUrbMs = nullptr,
                                        uint32_t* outQueueCount = nullptr) noexcept;
    void      SyncCachedTuningFromShmOrStats(uint32_t sampleRateHz,
                                             bool clampCachedOnFailure,
                                             uint32_t* outUrbMs = nullptr,
                                             uint32_t* outQueueCount = nullptr) noexcept;
    bool      ApplyFormatToKernel(uint32_t sampleRateHz,
                                  uint32_t bufferFrames,
                                  DWORD* outLastError = nullptr) noexcept;
    bool      IsShmActiveRangeFullyLocked() const noexcept;
    uint32_t  ResolveSupportedRateHz(ASIOSampleRate rate) const noexcept;
    void      ResolveEffectiveAsioUrbAndQueue(uint32_t sampleRateHz,
                                              uint32_t& outUrbMs,
                                              uint32_t& outQueueCount,
                                              uint32_t* outBatchMult = nullptr,
                                              uint32_t* outRingCap = nullptr) const noexcept;
    AsioOutputLatencyInfo QueryCurrentOutputLatencyInfo() const noexcept;
    void      SetErrorText(const char* msg) noexcept;
    void      SetErrorMessage(const char* fmt, ...) noexcept;

    // Pure non-atomic POD state encapsulated in two trivial standard-layout structs
    // strictly after IASIO vptr and strictly before std::atomic/RAII subobjects
    // (zero vptr padding waste, zero x86 trailing gap, zero polymorphic offsetof,
    // zero C++17 subobject pointer-provenance UB).
    // Strict lock order: m_lc.lifecycleLock -> m_shm.shmLock.
    // RunLoop, getSamplePosition, getLatencies, and outputReady NEVER acquire m_lc.lifecycleLock.
    struct LifecyclePod {
        mutable CRITICAL_SECTION lifecycleLock;
        HANDLE                   hDevice;
        HANDLE                   hNotifyEvent;
        HANDLE                   hIoCancelEvent;
        uint32_t                 supportedRatesMask;
        bool                     streamOpened;
        bool                     buffersCreated;
        bool                     needsFormatReapply;
        bool                     hostFollowedPreferredBuf;
        uint32_t                 lastRateResetReqTargetBuf;
        HANDLE                   hPanelWatcherThread;
        HANDLE                   hPanelWatcherCancelEvent;
        HANDLE                   hPanelWatcherArmedEvent;
        int32_t*                 channelBuffers[2][2];
        ASIOCallbacks            callbacks;
        bool                     useTimeInfo;
    };

    // Shared memory view mapped by IOCTL_NUDDC_OPEN_STREAM (unmapped in EvtFileCleanup).
    // m_shm.shmLock guards m_shm.shmHeader mapping lifetime between concurrent getSamplePosition()
    // shared readers and disposeBuffers()/Shutdown() exclusive teardown (never held across
    // m_workerThread.Stop(), eliminating any deadlock with audio callback queries).
    // Isolated on its own 64B cache line (SRWLOCK_INIT == 0, covered by ZeroBytesNoSimd).
    struct alignas(64) ShmPod {
        mutable SRWLOCK   shmLock;
        uint8_t*          shmBase;
        NUDDC_SHM_HEADER* shmHeader;
        int32_t*          ringBase;
        uint32_t          ringCapacityFrames;
        size_t            shmTotalBytes;
        size_t            shmLockedBytes;
        size_t            shmTouchedBytes;
    };

    static_assert(std::is_trivial_v<LifecyclePod> && std::is_standard_layout_v<LifecyclePod>,
                  "NuddcAsioDriver::LifecyclePod must remain trivial standard-layout POD");
    static_assert(std::is_trivial_v<ShmPod> && std::is_standard_layout_v<ShmPod>,
                  "NuddcAsioDriver::ShmPod must remain trivial standard-layout POD");
    static_assert(alignof(ShmPod) == 64U,
                  "NuddcAsioDriver::ShmPod must be 64B cache-line aligned");
    static_assert(sizeof(SRWLOCK) == sizeof(void*),
                  "SRWLOCK must be a single pointer (SRWLOCK_INIT == 0)");

    LifecyclePod m_lc;
    ShmPod       m_shm;

    // All std::atomic<T> members placed strictly AFTER the pure POD block so
    // ZeroBytesNoSimd() never touches any std::atomic; isolated on a dedicated 64B line.
    alignas(64) std::atomic<LONG> m_refCount{1};
    std::atomic<bool>             m_initialized{false};
    std::atomic<uint32_t>         m_sampleRateHz{44100U};
    std::atomic<bool>             m_running{false};
    std::atomic<bool>             m_cancelPendingIo{false};
    std::atomic<bool>             m_stoppingWorker{false};
    std::atomic<bool>             m_doubleBufNeedsZero{false};
    std::atomic<uint64_t>         m_resetGen{0ULL};
    std::atomic<uint64_t>         m_activeStreamResetGen{0ULL};
    std::atomic<uint64_t>         m_bufferGen{0ULL};
    std::atomic<bool>             m_deferredDestroy{false};
    std::atomic<HMODULE>          m_deferredDestroyModule{nullptr};
    std::atomic<uint32_t>         m_bufferSize{0U};
    std::atomic<uint32_t>         m_lockDelaySamples{8U};
    std::atomic<uint32_t>         m_cachedUrbMs{16U};
    std::atomic<uint32_t>         m_cachedQueueCount{3U};
    std::atomic<uint32_t>         m_cachedBatchMult{1U};
    std::atomic<uint32_t>         m_lastObservedPrefBufRegVal{NUDDC_PREF_BUF_AUTO};
    std::atomic<uint32_t>         m_lastQueriedPrefBuf{0U};
    std::atomic<bool>             m_hostSupportsLatenciesChanged{false};
    std::atomic<bool>             m_hostSupportsResetRequest{false};
    std::atomic<uint64_t>         m_latencyNotifyInFlightGen{0ULL};
    std::atomic<bool>             m_latencyNotifyPending{false};
    std::atomic<bool>             m_playbackWatchActive{false};
    std::atomic<bool>             m_panelProcessActive{false};
    std::atomic<bool>             m_channelActive[2]{};

    // RAII subobjects (initialized via their own cold POD-zeroing constructors).
    PersistentVaBuffer            m_doubleBuf;
    PersistentObjectAndCodePin    m_persistentPins;
    MmcssAudioThread              m_workerThread;

    // Large NUL-terminated string buffers (first element NUL-initialized in ctor;
    // kept outside ZeroBytesNoSimd to avoid zeroing > 1 KB on every CreateInstance).
    wchar_t                       m_devicePath[512];
    char                          m_errorMessage[kASIOErrorMessageLength];
};
#pragma warning(pop)

static_assert(alignof(MmcssAudioThread) == 64U, "MmcssAudioThread must be 64B-aligned");
static_assert(alignof(NuddcAsioDriver) == 64U, "NuddcAsioDriver must be 64B-aligned");
static_assert(alignof(NuddcAsioDriver) <= 4096U, "NuddcAsioDriver must fit VirtualAlloc page alignment");

} // namespace nuddc::asio
