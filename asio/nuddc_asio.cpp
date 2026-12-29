// SPDX-License-Identifier: GPL-3.0-only
// WATERFALL NU-DDC Minimal ASIO 2.2 Driver
// IASIO 21-method implementation targeting WATERFALL NU-DDC KMDF 1.31 driver.

#include "nuddc_asio.h"
#include "class_factory.h"

#include <objbase.h>
#pragma warning(push)
#pragma warning(disable : 4201)
#include <cfgmgr32.h>
#pragma warning(pop)

#include <algorithm>
#include <cstdarg>
#include <cstring>

namespace nuddc::asio {

namespace {

constexpr ASIOInt32 kDriverVersion       = 0x00010201;
constexpr ASIOInt32 kBufferGranularity   = static_cast<ASIOInt32>(NUDDC_ASIO_BUFFER_GRANULARITY);
constexpr uint32_t  kDefaultLockDelay    = 8;

// Retry budget for ERROR_BUSY (STATUS_DEVICE_BUSY = WASAPI active) to absorb
// brief Chromium/Spotify post-pause silence tails without harming WASAPI.
// Uses WaitForSingleObject(hCancelEvent, 50ms) so stop()/disposeBuffers()/Shutdown()
// can interrupt the 400ms wait immediately (< 1ms).
constexpr uint32_t  kBusyRetryMaxAttempts = 8U;
constexpr DWORD     kBusyRetrySleepMs     = 50U;
constexpr SIZE_T    kShmWsExpandBytes     = static_cast<SIZE_T>(768U) * 1024U;
constexpr SIZE_T    kShmWsHeadroomBytes   = static_cast<SIZE_T>(256U) * 1024U;
constexpr char      kWasapiBusyErrorMsg[] =
    "NU-DDC is in use by WASAPI (stop Spotify/Browser/WASAPI playback first)";

__declspec(noinline) bool DeviceIoControlRetryBusy(HANDLE hDevice,
                              DWORD ioControlCode,
                              void* inBuf,
                              DWORD inBufSize,
                              void* outBuf,
                              DWORD outBufSize,
                              HANDLE hCancelEvent,
                              const std::atomic<bool>& cancelFlag,
                              DWORD& outBytesReturned,
                              DWORD& outLastError) noexcept
{
    outBytesReturned = 0U;
    outLastError     = ERROR_SUCCESS;

    for (uint32_t attempt = 0U; attempt <= kBusyRetryMaxAttempts; ++attempt) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            outLastError = ERROR_OPERATION_ABORTED;
            return false;
        }
        if (attempt > 0U) {
            if (hCancelEvent != nullptr) {
                if (WaitForSingleObject(hCancelEvent, kBusyRetrySleepMs) == WAIT_OBJECT_0 ||
                    cancelFlag.load(std::memory_order_acquire)) {
                    outLastError = ERROR_OPERATION_ABORTED;
                    return false;
                }
            } else {
                Sleep(kBusyRetrySleepMs);
                if (cancelFlag.load(std::memory_order_acquire)) {
                    outLastError = ERROR_OPERATION_ABORTED;
                    return false;
                }
            }
        }
        outBytesReturned = 0U;
        if (DeviceIoControl(hDevice,
                            ioControlCode,
                            inBuf,
                            inBufSize,
                            outBuf,
                            outBufSize,
                            &outBytesReturned,
                            nullptr) != FALSE) {
            outLastError = ERROR_SUCCESS;
            return true;
        }
        outLastError = GetLastError();
        if (outLastError != ERROR_BUSY) {
            return false;
        }
    }
    return false;
}

struct SupportedRateEntry {
    uint32_t rateHz;
    uint32_t capBit;
};

constexpr SupportedRateEntry kSupportedRatesV1[] = {
    {  44100U, NUDDC_RATE_BIT_44100  },
    {  48000U, NUDDC_RATE_BIT_48000  },
    {  88200U, NUDDC_RATE_BIT_88200  },
    {  96000U, NUDDC_RATE_BIT_96000  },
    { 176400U, NUDDC_RATE_BIT_176400 },
    { 192000U, NUDDC_RATE_BIT_192000 },
    { 352800U, NUDDC_RATE_BIT_352800 },
    { 384000U, NUDDC_RATE_BIT_384000 },
};

constexpr wchar_t kUserConfigRegSubKey[]      = L"Software\\NuddcUnofficial";
constexpr wchar_t kUserConfigPrefBufValue[]   = L"PreferredBufferFrames";

bool QueryNoMmcssDedicatedCoreOptIn() noexcept
{
    // HKCU\Software\NuddcUnofficial is not WoW64-redirected, so 64-bit GUI,
    // x64 nuddc_asio64.dll, and x86 nuddc_asio32.dll share this opt-in without UAC.
    return QueryNoMmcssDedicatedCoreOptInFromSubKey(kUserConfigRegSubKey);
}

uint32_t ReadPreferredBufferRegRaw() noexcept
{
    // HKCU\Software\NuddcUnofficial is not WoW64-redirected, so x64 nuddc-ctl,
    // x64 nuddc_asio64.dll, and x86 nuddc_asio32.dll share this value without UAC.
    // Sentinels: 0/absent=auto (1024/2048/4096), 1=harmonic (3528/3072/7056),
    //            2=harmonic-long (7056/6144), 64..8192 mult of 8 = fixed.
    DWORD regVal = NUDDC_PREF_BUF_AUTO;
    DWORD cbData = sizeof(regVal);
    const LSTATUS status = RegGetValueW(HKEY_CURRENT_USER,
                                        kUserConfigRegSubKey,
                                        kUserConfigPrefBufValue,
                                        RRF_RT_REG_DWORD,
                                        nullptr,
                                        &regVal,
                                        &cbData);
    return (status == ERROR_SUCCESS) ? static_cast<uint32_t>(regVal) : NUDDC_PREF_BUF_AUTO;
}

uint32_t GetPreferredBufferSizeForRate(uint32_t rateHz) noexcept
{
    return ResolvePreferredBufferFramesForRate(ReadPreferredBufferRegRaw(), rateHz);
}

constexpr uint32_t GetDefaultUrbMsForRate(uint32_t rateHz) noexcept
{
    return (rateHz >= 705600U) ? 1U : ((rateHz >= 352800U) ? 4U : 16U);
}

constexpr uint32_t ClampAsioUrbMsForRate(uint32_t requestedUrbMs, uint32_t rateHz) noexcept
{
    uint32_t u = requestedUrbMs;
    if (u != 1U && u != 2U && u != 4U && u != 8U && u != 16U) {
        u = GetDefaultUrbMsForRate(rateHz);
    }
    const uint32_t maxUrb = (rateHz >= 705600U) ? 1U : ((rateHz >= 352800U) ? 4U : 16U);
    return (u > maxUrb) ? maxUrb : u;
}

const wchar_t* FindLastBackslashW(const wchar_t* s) noexcept
{
    const wchar_t* last = nullptr;
    if (s != nullptr) {
        for (const wchar_t* p = s; *p != L'\0'; ++p) {
            if (*p == L'\\') {
                last = p;
            }
        }
    }
    return last;
}

size_t WideLength(const wchar_t* s) noexcept
{
    if (s == nullptr) {
        return 0U;
    }
    const wchar_t* p = s;
    while (*p != L'\0') {
        ++p;
    }
    return static_cast<size_t>(p - s);
}

bool WideEqualsAsciiI(const wchar_t* a, const wchar_t* asciiLiteral) noexcept
{
    if (a == nullptr || asciiLiteral == nullptr) {
        return false;
    }
    while (*a != L'\0' && *asciiLiteral != L'\0') {
        wchar_t ca = *a++;
        wchar_t cb = *asciiLiteral++;
        if (ca >= L'A' && ca <= L'Z') {
            ca = static_cast<wchar_t>(ca + (L'a' - L'A'));
        }
        if (cb >= L'A' && cb <= L'Z') {
            cb = static_cast<wchar_t>(cb + (L'a' - L'A'));
        }
        if (ca != cb) {
            return false;
        }
    }
    return (*a == L'\0') && (*asciiLiteral == L'\0');
}

// Zero-CRT bounded printf-subset formatter for SetErrorMessage().
// Supports %%, %s, %u, %lu, %d, %ld, %x, %lx, %X, %lX with optional 0-padding / width.
// Avoids linking UCRT stdio/float/locale machinery (__acrt_fltout / log10) into the VirtualLock'd DLL.
__declspec(noinline) void FormatMessageBoundedVa(char* dst,
                                                 size_t dstCap,
                                                 const char* fmt,
                                                 va_list args) noexcept
{
    if (dst == nullptr || dstCap == 0U) {
        return;
    }
    if (fmt == nullptr) {
        dst[0] = '\0';
        return;
    }

    size_t outPos = 0U;
    const size_t maxChars = dstCap - 1U;
    auto emitChar = [&](char c) noexcept {
        if (outPos < maxChars) {
            dst[outPos++] = c;
        }
    };
    auto emitUnsigned = [&](uint32_t val, uint32_t base, bool upper,
                            uint32_t minWidth, char padChar) noexcept {
        char digits[16];
        uint32_t count = 0U;
        if (val == 0U) {
            digits[count++] = '0';
        } else {
            const char* hex = upper ? "0123456789ABCDEF" : "0123456789abcdef";
            while (val != 0U && count < sizeof(digits)) {
                digits[count++] = hex[val % base];
                val /= base;
            }
        }
        while (count < minWidth) {
            emitChar(padChar);
            --minWidth;
        }
        for (uint32_t k = count; k > 0U; --k) {
            emitChar(digits[k - 1U]);
        }
    };

    for (const char* p = fmt; *p != '\0' && outPos < maxChars; ++p) {
        if (*p != '%') {
            emitChar(*p);
            continue;
        }
        ++p;
        if (*p == '\0') {
            break;
        }
        if (*p == '%') {
            emitChar('%');
            continue;
        }

        char padChar = ' ';
        if (*p == '0') {
            padChar = '0';
            ++p;
        }
        uint32_t width = 0U;
        while (*p >= '0' && *p <= '9') {
            if (width < 32U) {
                width = width * 10U + static_cast<uint32_t>(*p - '0');
            }
            ++p;
        }
        bool isLong = false;
        if (*p == 'l') {
            isLong = true;
            ++p;
        }
        const char spec = *p;
        if (spec == '\0') {
            break;
        }

        switch (spec) {
        case 's': {
            const char* s = va_arg(args, const char*);
            if (s == nullptr) {
                s = "(null)";
            }
            while (*s != '\0' && outPos < maxChars) {
                emitChar(*s++);
            }
            break;
        }
        case 'u': {
            const uint32_t v = isLong
                ? static_cast<uint32_t>(va_arg(args, unsigned long))
                : static_cast<uint32_t>(va_arg(args, unsigned int));
            emitUnsigned(v, 10U, false, width, padChar);
            break;
        }
        case 'd': {
            const int32_t sv = isLong
                ? static_cast<int32_t>(va_arg(args, long))
                : static_cast<int32_t>(va_arg(args, int));
            uint32_t mag = static_cast<uint32_t>(sv);
            if (sv < 0) {
                emitChar('-');
                if (width > 0U) {
                    --width;
                }
                mag = static_cast<uint32_t>(0U - mag);
            }
            emitUnsigned(mag, 10U, false, width, padChar);
            break;
        }
        case 'x':
        case 'X': {
            const uint32_t v = isLong
                ? static_cast<uint32_t>(va_arg(args, unsigned long))
                : static_cast<uint32_t>(va_arg(args, unsigned int));
            emitUnsigned(v, 16U, spec == 'X', width, padChar);
            break;
        }
        default:
            emitChar('%');
            emitChar(spec);
            break;
        }
    }

    dst[outPos] = '\0';
}

bool IsValidControlPanelExePath(const wchar_t* path) noexcept
{
    if (path == nullptr || path[0] == L'\0') {
        return false;
    }
    const wchar_t* slash = FindLastBackslashW(path);
    const wchar_t* leaf  = (slash != nullptr) ? (slash + 1) : path;
    if (!WideEqualsAsciiI(leaf, L"NuddcPanel.exe")) {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(path);
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0U);
}

bool QueryRegStringWow64(HKEY rootKey,
                         const wchar_t* subKey,
                         const wchar_t* valueName,
                         REGSAM wow64Flag,
                         wchar_t* outBuf,
                         size_t outCap) noexcept
{
    if (outBuf == nullptr || outCap == 0U) {
        return false;
    }
    outBuf[0] = L'\0';

    HKEY hKey = nullptr;
    if (RegOpenKeyExW(rootKey, subKey, 0, KEY_QUERY_VALUE | wow64Flag, &hKey) != ERROR_SUCCESS) {
        return false;
    }

    DWORD valueType = 0;
    DWORD cbData    = static_cast<DWORD>((outCap - 1U) * sizeof(wchar_t));
    const LSTATUS res = RegQueryValueExW(hKey,
                                         valueName,
                                         nullptr,
                                         &valueType,
                                         reinterpret_cast<LPBYTE>(outBuf),
                                         &cbData);
    RegCloseKey(hKey);

    if (res != ERROR_SUCCESS || (valueType != REG_SZ && valueType != REG_EXPAND_SZ) || cbData < sizeof(wchar_t)) {
        outBuf[0] = L'\0';
        return false;
    }

    const size_t chars = (std::min)(static_cast<size_t>(cbData / sizeof(wchar_t)), outCap - 1U);
    outBuf[chars] = L'\0';
    if (outBuf[0] == L'\0') {
        return false;
    }

    if (valueType == REG_EXPAND_SZ) {
        wchar_t expanded[MAX_PATH * 4] = {};
        const DWORD expCap = static_cast<DWORD>(sizeof(expanded) / sizeof(expanded[0]));
        const DWORD expLen = ExpandEnvironmentStringsW(outBuf, expanded, expCap);
        if (expLen == 0U || expLen > expCap || static_cast<size_t>(expLen) > outCap) {
            outBuf[0] = L'\0';
            return false;
        }
        std::memcpy(outBuf, expanded, static_cast<size_t>(expLen) * sizeof(wchar_t));
        outBuf[expLen - 1U] = L'\0';
    }

    return outBuf[0] != L'\0';
}

bool ResolveControlPanelExePath(wchar_t* outPath, size_t outCap) noexcept
{
    if (outPath == nullptr || outCap < 32U) {
        return false;
    }
    outPath[0] = L'\0';

    // 1. Check same directory as this loaded DLL (e.g. C:\Program Files\NUDDC_Unofficial\NuddcPanel.exe)
    HMODULE hSelf = DllGetModuleHandle();
    if (hSelf == nullptr) {
        (void)GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                 GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 reinterpret_cast<LPCWSTR>(&ResolveControlPanelExePath),
                                 &hSelf);
    }
    if (hSelf != nullptr) {
        wchar_t modPath[MAX_PATH * 2] = {};
        const DWORD modCap = static_cast<DWORD>(sizeof(modPath) / sizeof(modPath[0]));
        const DWORD modLen = GetModuleFileNameW(hSelf, modPath, modCap);
        if (modLen > 0U && modLen < modCap) {
            const wchar_t* lastSlash = FindLastBackslashW(modPath);
            if (lastSlash != nullptr) {
                const size_t dirLen = static_cast<size_t>(lastSlash - modPath) + 1U;
                constexpr wchar_t kLeaf[] = L"NuddcPanel.exe";
                constexpr size_t  kLeafLen = (sizeof(kLeaf) / sizeof(kLeaf[0])) - 1U;
                if (dirLen + kLeafLen < outCap) {
                    std::memcpy(outPath, modPath, dirLen * sizeof(wchar_t));
                    std::memcpy(outPath + dirLen, kLeaf, (kLeafLen + 1U) * sizeof(wchar_t));
                    if (IsValidControlPanelExePath(outPath)) {
                        return true;
                    }
                }
            }
        }
    }

    // 2. HKLM\Software\NuddcUnofficial\PanelPath (admin-protected key, avoids HKCU hijack from elevated DAWs)
    if (QueryRegStringWow64(HKEY_LOCAL_MACHINE, kUserConfigRegSubKey, L"PanelPath", KEY_WOW64_64KEY, outPath, outCap) &&
        IsValidControlPanelExePath(outPath)) {
        return true;
    }

    outPath[0] = L'\0';
    return false;
}

constexpr uint32_t ClampAsioQueueCountForRate(uint32_t requestedQueue, uint32_t rateHz) noexcept
{
    uint32_t q = requestedQueue;
    if (q < NUDDC_MIN_QUEUE_COUNT || q > NUDDC_MAX_QUEUE_COUNT) {
        q = 3U;
    }
    const uint32_t maxQueue = (rateHz >= 352800U) ? 4U : 6U;
    return (q > maxQueue) ? maxQueue : q;
}

constexpr bool IsPowerOfTwo(uint32_t x) noexcept
{
    return (x != 0U) && ((x & (x - 1U)) == 0U);
}

void CopyStringBounded(char* dst, size_t dstBytes, const char* src) noexcept
{
    if (dst == nullptr || dstBytes == 0U) {
        return;
    }
    if (src == nullptr) {
        dst[0] = '\0';
        return;
    }
    const size_t srcLen  = std::strlen(src);
    const size_t copyLen = (srcLen < dstBytes - 1U) ? srcLen : (dstBytes - 1U);
    if (copyLen > 0U) {
        std::memcpy(dst, src, copyLen);
    }
    dst[copyLen] = '\0';
}

__declspec(noinline) uint64_t QueryNowNanoseconds() noexcept
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const uint64_t ticks = (now.QuadPart > 0) ? static_cast<uint64_t>(now.QuadPart) : 0ULL;
    return QpcTicksToNanoseconds(ticks, GetCachedQpcFrequencyHz());
}

class ScopedCriticalSection final {
public:
    explicit ScopedCriticalSection(CRITICAL_SECTION& cs) noexcept : m_cs(cs)
    {
        EnterCriticalSection(&m_cs);
    }
    ~ScopedCriticalSection() noexcept
    {
        LeaveCriticalSection(&m_cs);
    }
    ScopedCriticalSection(const ScopedCriticalSection&) = delete;
    ScopedCriticalSection& operator=(const ScopedCriticalSection&) = delete;

private:
    CRITICAL_SECTION& m_cs;
};

class ScopedModuleHandle final {
public:
    explicit ScopedModuleHandle(HMODULE hMod) noexcept : m_hMod(hMod) {}
    ~ScopedModuleHandle() noexcept
    {
        if (m_hMod != nullptr) {
            FreeLibrary(m_hMod);
        }
    }
    ScopedModuleHandle(const ScopedModuleHandle&) = delete;
    ScopedModuleHandle& operator=(const ScopedModuleHandle&) = delete;

    HMODULE Get() const noexcept { return m_hMod; }

private:
    HMODULE m_hMod = nullptr;
};

class ScopedProcessHeapAlloc final {
public:
    explicit ScopedProcessHeapAlloc(void* ptr) noexcept : m_ptr(ptr) {}
    ~ScopedProcessHeapAlloc() noexcept
    {
        if (m_ptr != nullptr) {
            HeapFree(GetProcessHeap(), 0, m_ptr);
        }
    }
    ScopedProcessHeapAlloc(const ScopedProcessHeapAlloc&) = delete;
    ScopedProcessHeapAlloc& operator=(const ScopedProcessHeapAlloc&) = delete;

private:
    void* m_ptr = nullptr;
};

struct ResetNotifierContext {
    NuddcAsioDriver*                     driver;
    HMODULE                              hModSelf;
    uint64_t                             expectedGen;
    decltype(ASIOCallbacks::asioMessage) asioMessage;
};

struct PanelWatcherContext {
    NuddcAsioDriver* driver;
    HANDLE           hProcess;
    HANDLE           hCancelEvent;
    uint64_t         expectedBufGen;
};

} // namespace

// =========================================================================
// Lifecycle & IUnknown
// =========================================================================

NuddcAsioDriver::NuddcAsioDriver() noexcept
{
    InitializeCriticalSection(&m_lifecycleLock);
    m_devicePath[0]   = L'\0';
    m_errorMessage[0] = '\0';
    m_channelActive[0].store(false, std::memory_order_relaxed);
    m_channelActive[1].store(false, std::memory_order_relaxed);
    DllAddRef();
}

NuddcAsioDriver::~NuddcAsioDriver() noexcept
{
    Shutdown();
    m_persistentPins.Release();
    DeleteCriticalSection(&m_lifecycleLock);
    DllRelease();
}

bool NuddcAsioDriver::TryAddRef() noexcept
{
    LONG cur = m_refCount.load(std::memory_order_acquire);
    while (cur > 0) {
        if (m_refCount.compare_exchange_weak(cur,
                                             cur + 1,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

void NuddcAsioDriver::OnUnexpectedKernelStopThunk(void* ctx, AsioMessageFn asioMessage) noexcept
{
    auto* driver = static_cast<NuddcAsioDriver*>(ctx);
    if (driver != nullptr) {
        driver->LaunchAsyncResetNotifier(asioMessage);
    }
}

void NuddcAsioDriver::OnLatenciesChangedThunk(void* ctx, AsioMessageFn asioMessage) noexcept
{
    auto* driver = static_cast<NuddcAsioDriver*>(ctx);
    if (driver != nullptr) {
        driver->LaunchAsyncLatenciesChangedNotifier(asioMessage);
    }
}

bool NuddcAsioDriver::OnPrefBufCheckThunk(void* ctx) noexcept
{
    auto* driver = static_cast<NuddcAsioDriver*>(ctx);
    if (driver == nullptr) {
        return false;
    }
    return driver->CheckAndNotifyPreferredBufferChange(
        driver->m_activeStreamBufGen.load(std::memory_order_acquire));
}

bool NuddcAsioDriver::SpawnDetachedNotifierThread(LPTHREAD_START_ROUTINE threadProc,
                                                  uint64_t expectedGen,
                                                  AsioMessageFn asioMsg) noexcept
{
    // Acquire a COM reference safely (never resurrect a dying object with refCount == 0).
    if (!TryAddRef()) {
        return false;
    }

    // Pin our own DLL module so COM/DllCanUnloadNow() cannot unmap code while the
    // detached notifier thread is executing.
    HMODULE hModSelf = nullptr;
    (void)GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
        reinterpret_cast<LPCWSTR>(threadProc),
        &hModSelf);

    auto* ctx = static_cast<ResetNotifierContext*>(
        HeapAlloc(GetProcessHeap(), 0, sizeof(ResetNotifierContext)));
    if (ctx == nullptr) {
        Release();
        if (hModSelf != nullptr) {
            FreeLibrary(hModSelf);
        }
        return false;
    }

    ctx->driver      = this;
    ctx->hModSelf    = hModSelf;
    ctx->expectedGen = expectedGen;
    ctx->asioMessage = asioMsg;

    HANDLE hThread = CreateThread(nullptr, 0, threadProc, ctx, 0, nullptr);
    if (hThread == nullptr) {
        HeapFree(GetProcessHeap(), 0, ctx);
        Release();
        if (hModSelf != nullptr) {
            FreeLibrary(hModSelf);
        }
        return false;
    }

    // Detached: NEVER joined in stop() -> zero AB-BA deadlock with SendMessage or host mutexes.
    CloseHandle(hThread);
    return true;
}

void NuddcAsioDriver::LaunchAsyncLatenciesChangedNotifier(AsioMessageFn asioMsg) noexcept
{
    if (asioMsg == nullptr || !m_hostSupportsLatenciesChanged.load(std::memory_order_acquire)) {
        return;
    }

    const uint64_t expectedGen = m_activeStreamResetGen.load(std::memory_order_acquire);
    if (expectedGen == 0ULL || m_resetGen.load(std::memory_order_acquire) != expectedGen) {
        return;
    }

    m_latencyNotifyPending.store(true, std::memory_order_release);
    uint64_t curInFlight = m_latencyNotifyInFlightGen.load(std::memory_order_acquire);
    for (;;) {
        if (curInFlight == expectedGen) {
            // Coalesce burst live tuning edits onto the active notifier for this stream run.
            return;
        }
        if (m_latencyNotifyInFlightGen.compare_exchange_weak(
                curInFlight, expectedGen, std::memory_order_acq_rel, std::memory_order_acquire)) {
            break;
        }
    }

    if (!SpawnDetachedNotifierThread(&NuddcAsioDriver::LatencyNotifierThreadProc,
                                     expectedGen,
                                     asioMsg)) {
        uint64_t expectedInFlight = expectedGen;
        (void)m_latencyNotifyInFlightGen.compare_exchange_strong(
            expectedInFlight, 0ULL, std::memory_order_acq_rel, std::memory_order_acquire);
    }
}

DWORD WINAPI NuddcAsioDriver::LatencyNotifierThreadProc(LPVOID param) noexcept
{
    auto* ctx = static_cast<ResetNotifierContext*>(param);
    if (ctx == nullptr) {
        return 0;
    }

    NuddcAsioDriver* const driver      = ctx->driver;
    HMODULE const          hModSelf    = ctx->hModSelf;
    const uint64_t         expectedGen = ctx->expectedGen;
    const AsioMessageFn    asioMessage = ctx->asioMessage;
    HeapFree(GetProcessHeap(), 0, ctx);

    if (driver != nullptr) {
        bool releasedInFlight = false;
        for (;;) {
            if (driver->m_resetGen.load(std::memory_order_acquire) != expectedGen ||
                !driver->m_running.load(std::memory_order_acquire)) {
                break;
            }
            driver->m_latencyNotifyPending.store(false, std::memory_order_release);
            if (asioMessage != nullptr) {
                (void)asioMessage(kAsioLatenciesChanged, 0, nullptr, nullptr);
            }
            if (!driver->m_latencyNotifyPending.load(std::memory_order_acquire)) {
                uint64_t expectedInFlight = expectedGen;
                if (!driver->m_latencyNotifyInFlightGen.compare_exchange_strong(
                        expectedInFlight, 0ULL, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    releasedInFlight = true;
                    break;
                }
                releasedInFlight = true;
                if (driver->m_resetGen.load(std::memory_order_acquire) != expectedGen ||
                    !driver->m_running.load(std::memory_order_acquire) ||
                    !driver->m_latencyNotifyPending.load(std::memory_order_acquire)) {
                    break;
                }
                uint64_t zeroGen = 0ULL;
                if (!driver->m_latencyNotifyInFlightGen.compare_exchange_strong(
                        zeroGen, expectedGen, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    break;
                }
                releasedInFlight = false;
            }
        }
        if (!releasedInFlight) {
            uint64_t expectedInFlight = expectedGen;
            (void)driver->m_latencyNotifyInFlightGen.compare_exchange_strong(
                expectedInFlight, 0ULL, std::memory_order_acq_rel, std::memory_order_acquire);
        }
        driver->Release();
    }

    if (hModSelf != nullptr) {
        FreeLibraryAndExitThread(hModSelf, 0);
    }
    return 0;
}

void NuddcAsioDriver::LaunchAsyncBufferResetNotifier(AsioMessageFn asioMsg,
                                                     uint64_t expectedBufGen) noexcept
{
    if (asioMsg == nullptr || !m_hostSupportsResetRequest.load(std::memory_order_acquire)) {
        return;
    }
    if (m_bufferGen.load(std::memory_order_acquire) != expectedBufGen) {
        return;
    }
    (void)SpawnDetachedNotifierThread(&NuddcAsioDriver::BufferResetNotifierThreadProc,
                                      expectedBufGen,
                                      asioMsg);
}

DWORD WINAPI NuddcAsioDriver::BufferResetNotifierThreadProc(LPVOID param) noexcept
{
    auto* ctx = static_cast<ResetNotifierContext*>(param);
    if (ctx == nullptr) {
        return 0;
    }

    NuddcAsioDriver* const driver         = ctx->driver;
    HMODULE const          hModSelf       = ctx->hModSelf;
    const uint64_t         expectedBufGen = ctx->expectedGen;
    const AsioMessageFn    asioMessage    = ctx->asioMessage;
    HeapFree(GetProcessHeap(), 0, ctx);

    if (driver != nullptr) {
        if (driver->m_bufferGen.load(std::memory_order_acquire) == expectedBufGen &&
            asioMessage != nullptr) {
            (void)asioMessage(kAsioResetRequest, 0, nullptr, nullptr);
        }
        driver->Release();
    }

    if (hModSelf != nullptr) {
        FreeLibraryAndExitThread(hModSelf, 0);
    }
    return 0;
}

bool NuddcAsioDriver::CheckAndNotifyPreferredBufferChange(uint64_t expectedBufGen) noexcept
{
    if (!m_hostSupportsResetRequest.load(std::memory_order_acquire) ||
        m_bufferGen.load(std::memory_order_acquire) != expectedBufGen) {
        return false;
    }

    const uint32_t curRegVal = ReadPreferredBufferRegRaw();
    uint32_t       prevRegVal = m_lastObservedPrefBufRegVal.load(std::memory_order_acquire);
    uint32_t       newRecommended = 0U;
    if (!ShouldRequestResetOnPrefBufRegChange(
            prevRegVal,
            curRegVal,
            m_sampleRateHz.load(std::memory_order_acquire),
            m_bufferSize.load(std::memory_order_acquire),
            newRecommended)) {
        if (curRegVal != prevRegVal) {
            (void)m_lastObservedPrefBufRegVal.compare_exchange_strong(
                prevRegVal, curRegVal, std::memory_order_acq_rel, std::memory_order_acquire);
        }
        return false;
    }

    if (!m_lastObservedPrefBufRegVal.compare_exchange_strong(
            prevRegVal, curRegVal, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return false;
    }

    LaunchAsyncBufferResetNotifier(m_callbacks.asioMessage, expectedBufGen);
    return true;
}

void NuddcAsioDriver::StartPanelWatcherLocked(HANDLE hProcess, uint64_t expectedBufGen) noexcept
{
    StopPanelWatcherLocked();

    if (m_hPanelWatcherCancelEvent == nullptr) {
        m_hPanelWatcherCancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (m_hPanelWatcherCancelEvent == nullptr) {
            if (hProcess != nullptr) {
                CloseHandle(hProcess);
            }
            return;
        }
    } else {
        ResetEvent(m_hPanelWatcherCancelEvent);
    }

    auto* ctx = static_cast<PanelWatcherContext*>(
        HeapAlloc(GetProcessHeap(), 0, sizeof(PanelWatcherContext)));
    if (ctx == nullptr) {
        if (hProcess != nullptr) {
            CloseHandle(hProcess);
        }
        return;
    }

    ctx->driver         = this;
    ctx->hProcess       = hProcess;
    ctx->hCancelEvent   = m_hPanelWatcherCancelEvent;
    ctx->expectedBufGen = expectedBufGen;

    HANDLE hThread = CreateThread(nullptr,
                                  0,
                                  &NuddcAsioDriver::PanelWatcherThreadProc,
                                  ctx,
                                  0,
                                  nullptr);
    if (hThread == nullptr) {
        HeapFree(GetProcessHeap(), 0, ctx);
        if (hProcess != nullptr) {
            CloseHandle(hProcess);
        }
        return;
    }

    m_hPanelWatcherThread = hThread;
}

void NuddcAsioDriver::StopPanelWatcherLocked() noexcept
{
    if (m_hPanelWatcherCancelEvent != nullptr) {
        SetEvent(m_hPanelWatcherCancelEvent);
    }
    if (m_hPanelWatcherThread != nullptr) {
        WaitForSingleObject(m_hPanelWatcherThread, INFINITE);
        CloseHandle(m_hPanelWatcherThread);
        m_hPanelWatcherThread = nullptr;
    }
}

DWORD WINAPI NuddcAsioDriver::PanelWatcherThreadProc(LPVOID param) noexcept
{
    auto* ctx = static_cast<PanelWatcherContext*>(param);
    if (ctx == nullptr) {
        return 0;
    }

    NuddcAsioDriver* const driver         = ctx->driver;
    HANDLE                 hProcess       = ctx->hProcess;
    HANDLE const           hCancelEvent   = ctx->hCancelEvent;
    const uint64_t         expectedBufGen = ctx->expectedBufGen;
    HeapFree(GetProcessHeap(), 0, ctx);

    HKEY   hRegKey   = nullptr;
    HANDLE hRegEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    auto armRegNotify = [&]() noexcept -> bool {
        if (hRegEvent == nullptr) {
            return false;
        }
        if (hRegKey == nullptr) {
            if (RegOpenKeyExW(HKEY_CURRENT_USER,
                              kUserConfigRegSubKey,
                              0,
                              KEY_NOTIFY | KEY_QUERY_VALUE,
                              &hRegKey) != ERROR_SUCCESS) {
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
    };

    bool regArmed = armRegNotify();
    bool processExited = (hProcess == nullptr);
    uint64_t exitTick = processExited ? GetTickCount64() : 0ULL;
    constexpr uint64_t kPostExitWatchMs = 120000ULL;

    for (;;) {
        if (driver == nullptr ||
            driver->m_bufferGen.load(std::memory_order_acquire) != expectedBufGen) {
            break;
        }

        HANDLE waitHandles[3] = { hCancelEvent, nullptr, nullptr };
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

        const DWORD pollMs = regArmed ? 5000U : 1000U;
        const DWORD waitRes = WaitForMultipleObjects(handleCount, waitHandles, FALSE, pollMs);
        if (waitRes == WAIT_OBJECT_0 || waitRes == WAIT_FAILED) {
            break;
        }

        if (procIdx != 0xFFFFFFFFU && waitRes == (WAIT_OBJECT_0 + procIdx)) {
            CloseHandle(hProcess);
            hProcess      = nullptr;
            processExited = true;
            exitTick      = GetTickCount64();
        }
        if (regIdx != 0xFFFFFFFFU && waitRes == (WAIT_OBJECT_0 + regIdx)) {
            regArmed = armRegNotify();
        } else if (!regArmed) {
            regArmed = armRegNotify();
        }

        if (driver->CheckAndNotifyPreferredBufferChange(expectedBufGen)) {
            break;
        }

        if (processExited && (GetTickCount64() - exitTick) >= kPostExitWatchMs) {
            break;
        }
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
    return 0;
}

void NuddcAsioDriver::LaunchAsyncResetNotifier(AsioMessageFn asioMsg) noexcept
{
    if (asioMsg == nullptr) {
        return;
    }

    const uint64_t expectedGen = m_activeStreamResetGen.load(std::memory_order_acquire);
    if (m_resetGen.load(std::memory_order_acquire) != expectedGen) {
        return;
    }
    (void)SpawnDetachedNotifierThread(&NuddcAsioDriver::ResetNotifierThreadProc,
                                      expectedGen,
                                      asioMsg);
}

DWORD WINAPI NuddcAsioDriver::ResetNotifierThreadProc(LPVOID param) noexcept
{
    auto* ctx = static_cast<ResetNotifierContext*>(param);
    if (ctx == nullptr) {
        return 0;
    }

    NuddcAsioDriver* const driver      = ctx->driver;
    HMODULE const          hModSelf    = ctx->hModSelf;
    const uint64_t         expectedGen = ctx->expectedGen;
    const AsioMessageFn    asioMessage = ctx->asioMessage;
    HeapFree(GetProcessHeap(), 0, ctx);

    if (driver != nullptr) {
        // Wait briefly for the worker thread to clear its TID and exit ThreadEntryProc so
        // synchronous host stop()/disposeBuffers()/Release() inside asioMessage completes cleanly.
        const uint64_t t0 = GetTickCount64();
        while (driver->m_workerThread.HasActiveWorkerId() &&
               driver->m_resetGen.load(std::memory_order_acquire) == expectedGen &&
               (GetTickCount64() - t0) < 50ULL) {
            SwitchToThread();
        }

        if (driver->m_resetGen.load(std::memory_order_acquire) == expectedGen &&
            asioMessage != nullptr) {
            (void)asioMessage(kAsioResetRequest, 0, nullptr, nullptr);
        }

        // Release our COM ref off-worker-thread (safely runs ~NuddcAsioDriver() if host
        // synchronously called ASIOExit()/Release() inside asioMessage).
        driver->Release();
    }

    if (hModSelf != nullptr) {
        FreeLibraryAndExitThread(hModSelf, 0);
    }
    return 0;
}

void NuddcAsioDriver::DeferredDestroyTrampoline(void* ctx) noexcept
{
    auto* driver = static_cast<NuddcAsioDriver*>(ctx);
    if (driver == nullptr) {
        return;
    }
    if (!driver->m_deferredDestroy.load(std::memory_order_acquire)) {
        return;
    }

    HMODULE const hModSelf = driver->m_deferredDestroyModule.exchange(nullptr, std::memory_order_acq_rel);
    // Close our own thread handle before ~NuddcAsioDriver() -> Shutdown() so stop() does not
    // self-join on the current thread (m_workerThreadId was already cleared to 0 by ThreadEntryProc).
    driver->m_workerThread.DetachCurrentThreadHandle();
    driver->~NuddcAsioDriver();
    FreeAlignedHeap(driver);

    if (hModSelf != nullptr) {
        FreeLibraryAndExitThread(hModSelf, 0);
    }
}

HRESULT STDMETHODCALLTYPE NuddcAsioDriver::QueryInterface(REFIID riid, _COM_Outptr_ void** ppvObject)
{
    if (ppvObject == nullptr) {
        return E_POINTER;
    }
    *ppvObject = nullptr;

    // Windows ASIO hosts query the driver's own CLSID as IID (as well as IID_IUnknown).
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, CLSID_NuddcAsio)) {
        *ppvObject = static_cast<IASIO*>(this);
        AddRef();
        return S_OK;
    }

    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE NuddcAsioDriver::AddRef()
{
    return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
}

ULONG STDMETHODCALLTYPE NuddcAsioDriver::Release()
{
    const LONG remaining = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) {
        if (m_workerThread.IsOnWorkerThread()) {
            // Pathological host dropped final COM ref synchronously on the audio worker thread
            // (e.g. inside bufferSwitch()). Pin our DLL and defer destruction until ThreadEntryProc
            // clears m_workerThreadId and finishes every member access.
            HMODULE hModSelf = nullptr;
            (void)GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                reinterpret_cast<LPCWSTR>(&NuddcAsioDriver::DeferredDestroyTrampoline),
                &hModSelf);
            m_deferredDestroyModule.store(hModSelf, std::memory_order_release);
            m_deferredDestroy.store(true, std::memory_order_release);
            m_resetGen.fetch_add(1ULL, std::memory_order_acq_rel);
            m_bufferGen.fetch_add(1ULL, std::memory_order_acq_rel);
            m_running.store(false, std::memory_order_release);
            m_workerThread.RequestAsyncStop();
            return 0;
        }
        // Keep DLL lock count >= 1 across destructor + VirtualFree to narrow DllCanUnloadNow races.
        DllAddRef();
        this->~NuddcAsioDriver();
        FreeAlignedHeap(this);
        DllRelease();
        return 0;
    }
    return static_cast<ULONG>(remaining);
}

// =========================================================================
// Internal Device & Buffer Management Helpers
// =========================================================================

void NuddcAsioDriver::SetErrorMessage(const char* fmt, ...) noexcept
{
    va_list args;
    va_start(args, fmt);
    FormatMessageBoundedVa(m_errorMessage, sizeof(m_errorMessage), fmt, args);
    va_end(args);
}

void NuddcAsioDriver::SignalPendingIoCancel() noexcept
{
    m_cancelPendingIo.store(true, std::memory_order_release);
    AcquireSRWLockShared(&m_shmLock);
    if (m_hIoCancelEvent != nullptr) {
        SetEvent(m_hIoCancelEvent);
    }
    ReleaseSRWLockShared(&m_shmLock);
}

bool NuddcAsioDriver::ProbeAndOpenNuddcDosDevice(bool& outHardError) noexcept
{
    outHardError    = false;
    m_devicePath[0] = L'\0';

    // [RT6-1 / A11a] Zero-DLL device discovery via KERNEL32!QueryDosDeviceW(nullptr, ...)
    // with progressive buffer growth (32 -> 128 -> 512 -> 1024 KiB), strict written <= cap
    // clamp, 2-pass priority scan (VID_20B1&PID_3066 first, GUID fallback second), and
    // single-CreateFileW direct open (0 cfgmgr32.dll load on live hits).
    static constexpr size_t kCapTiersChars[4] = {
        16384U,   // 32 KiB
        65536U,   // 128 KiB
        262144U,  // 512 KiB
        524288U   // 1024 KiB
    };

    wchar_t* dosBuf       = nullptr;
    size_t   usedCap      = 0U;
    size_t   writtenChars = 0U;

    for (size_t tier = 0U; tier < 4U; ++tier) {
        const size_t capChars = kCapTiersChars[tier];
        wchar_t* raw = static_cast<wchar_t*>(
            HeapAlloc(GetProcessHeap(), 0, capChars * sizeof(wchar_t)));
        if (raw == nullptr) {
            return false;
        }
        raw[0]            = L'\0';
        raw[capChars - 1] = L'\0';

        const DWORD res = QueryDosDeviceW(nullptr, raw, static_cast<DWORD>(capChars));
        if (res > 0U) {
            dosBuf       = raw;
            usedCap      = capChars;
            writtenChars = (static_cast<size_t>(res) <= capChars) ? static_cast<size_t>(res) : capChars;
            dosBuf[usedCap - 1U] = L'\0';
            break;
        }
        const DWORD err = GetLastError();
        HeapFree(GetProcessHeap(), 0, raw);
        if (err != ERROR_INSUFFICIENT_BUFFER) {
            return false;
        }
    }

    if (dosBuf == nullptr || writtenChars == 0U) {
        return false;
    }
    ScopedProcessHeapAlloc dosBufGuard(dosBuf);

    bool opened = false;
    (void)ForEachNuddcDosDeviceInQueryBuffer(
        dosBuf, writtenChars, usedCap,
        [&](const wchar_t* entry, size_t entryLen) noexcept -> bool {
            wchar_t candidate[_countof(m_devicePath)];
            if (4U + entryLen >= _countof(candidate)) {
                return false;
            }
            candidate[0] = L'\\';
            candidate[1] = L'\\';
            candidate[2] = L'?';
            candidate[3] = L'\\';
            std::wmemcpy(candidate + 4U, entry, entryLen);
            candidate[4U + entryLen] = L'\0';

            HANDLE hDev = CreateFileW(candidate,
                                      GENERIC_READ | GENERIC_WRITE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr,
                                      OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL,
                                      nullptr);
            if (hDev != INVALID_HANDLE_VALUE) {
                std::wmemcpy(m_devicePath, candidate, 4U + entryLen + 1U);
                AcquireSRWLockExclusive(&m_shmLock);
                CloseDeviceHandle();
                m_hDevice = hDev;
                ReleaseSRWLockExclusive(&m_shmLock);
                opened = true;
                return true;
            }

            const DWORD err = GetLastError();
            if (IsNuddcAccessConflictError(err)) {
                // Real live device reported sharing violation / busy / access denied:
                // stop immediately and do NOT fall back to cfgmgr32.dll.
                SetErrorMessage("CreateFileW on NU-DDC failed (err=%lu)", err);
                outHardError = true;
                return true;
            }
            // Stale / unplugged PnP symlink: skip and continue scanning.
            return false;
        });

    return opened;
}

bool NuddcAsioDriver::EnumerateDevicePath() noexcept
{
    m_devicePath[0] = L'\0';

    // Dynamically load cfgmgr32.dll strictly from System32 and release on all exit paths,
    // eliminating static SETUPAPI.dll linkage and its transitive DLL/thread overhead.
    ScopedModuleHandle cfgMgr(
        LoadLibraryExW(L"cfgmgr32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
    if (cfgMgr.Get() == nullptr) {
        SetErrorMessage("LoadLibraryExW(cfgmgr32.dll) failed (err=%lu)", GetLastError());
        return false;
    }

    using FnCmGetDeviceInterfaceListSizeW = CONFIGRET(WINAPI*)(
        PULONG pulLen,
        LPGUID InterfaceClassGuid,
        DEVINSTID_W pDeviceID,
        ULONG ulFlags);
    using FnCmGetDeviceInterfaceListW = CONFIGRET(WINAPI*)(
        LPGUID InterfaceClassGuid,
        DEVINSTID_W pDeviceID,
        PZZWSTR Buffer,
        ULONG BufferLen,
        ULONG ulFlags);

    const auto pGetListSize = reinterpret_cast<FnCmGetDeviceInterfaceListSizeW>(
        GetProcAddress(cfgMgr.Get(), "CM_Get_Device_Interface_List_SizeW"));
    const auto pGetList = reinterpret_cast<FnCmGetDeviceInterfaceListW>(
        GetProcAddress(cfgMgr.Get(), "CM_Get_Device_Interface_ListW"));
    if (pGetListSize == nullptr || pGetList == nullptr) {
        SetErrorMessage("cfgmgr32.dll missing CM_Get_Device_Interface_List*W exports");
        return false;
    }

    GUID devInterfaceGuid = NUDDC_DEVINTERFACE_GUID_INIT;
    wchar_t stackBuf[1024];
    constexpr uint32_t kCmMaxBufferSmallRetries = 4U;

    for (uint32_t attempt = 0U; attempt <= kCmMaxBufferSmallRetries; ++attempt) {
        ULONG listChars = 0UL;
        const CONFIGRET sizeCr = pGetListSize(&listChars,
                                              &devInterfaceGuid,
                                              nullptr,
                                              CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (sizeCr != CR_SUCCESS) {
            SetErrorMessage("CM_Get_Device_Interface_List_SizeW failed (cr=0x%08lX)",
                            static_cast<unsigned long>(sizeCr));
            return false;
        }
        if (listChars <= 1UL) {
            SetErrorMessage("NU-DDC KMDF device not found");
            return false;
        }
        if (listChars > kCmMaxListChars) {
            SetErrorMessage("NU-DDC device interface list too large (%lu chars)",
                            static_cast<unsigned long>(listChars));
            return false;
        }

        wchar_t* listBuf = stackBuf;
        wchar_t* heapBuf = nullptr;
        if (listChars > static_cast<ULONG>(_countof(stackBuf))) {
            heapBuf = static_cast<wchar_t*>(
                HeapAlloc(GetProcessHeap(), 0, static_cast<SIZE_T>(listChars) * sizeof(wchar_t)));
            if (heapBuf == nullptr) {
                SetErrorMessage("Out of memory enumerating NU-DDC device");
                return false;
            }
            listBuf = heapBuf;
        }
        ScopedProcessHeapAlloc heapGuard(heapBuf);

        // Pre-initialize front and tail sentinels before CM_Get_Device_Interface_ListW.
        listBuf[0]               = L'\0';
        listBuf[listChars - 1UL] = L'\0';

        const CONFIGRET listCr = pGetList(&devInterfaceGuid,
                                          nullptr,
                                          listBuf,
                                          listChars,
                                          CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (listCr == CR_BUFFER_SMALL) {
            continue;
        }
        if (listCr != CR_SUCCESS) {
            SetErrorMessage("CM_Get_Device_Interface_ListW failed (cr=0x%08lX)",
                            static_cast<unsigned long>(listCr));
            return false;
        }

        // Explicit NUL termination guard against malformed/unterminated provider output.
        if (listBuf[listChars - 1UL] != L'\0') {
            listBuf[listChars - 1UL] = L'\0';
            SetErrorMessage("NU-DDC device interface list missing NUL terminator");
            return false;
        }

        if (SelectFirstDeviceInterfaceFromMultiSz(listBuf,
                                                  static_cast<size_t>(listChars),
                                                  m_devicePath,
                                                  _countof(m_devicePath))) {
            return true;
        }
        if (listBuf[0] == L'\0') {
            SetErrorMessage("NU-DDC KMDF device not found");
        } else {
            SetErrorMessage("NU-DDC device interface path invalid");
        }
        return false;
    }

    SetErrorMessage("CM_Get_Device_Interface_ListW exhausted retries (CR_BUFFER_SMALL)");
    return false;
}

bool NuddcAsioDriver::OpenDeviceHandle() noexcept
{
    if (m_devicePath[0] == L'\0') {
        AcquireSRWLockExclusive(&m_shmLock);
        CloseDeviceHandle();
        ReleaseSRWLockExclusive(&m_shmLock);
        return false;
    }

    // FILE_SHARE_READ | FILE_SHARE_WRITE allows nuddc-ctl.exe to open concurrent control handles.
    HANDLE hDev = CreateFileW(m_devicePath,
                              GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr,
                              OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (hDev == INVALID_HANDLE_VALUE) {
        SetErrorMessage("CreateFileW on NU-DDC failed (err=%lu)", GetLastError());
        AcquireSRWLockExclusive(&m_shmLock);
        CloseDeviceHandle();
        ReleaseSRWLockExclusive(&m_shmLock);
        return false;
    }

    AcquireSRWLockExclusive(&m_shmLock);
    CloseDeviceHandle();
    m_hDevice = hDev;
    ReleaseSRWLockExclusive(&m_shmLock);
    return true;
}

void NuddcAsioDriver::CloseDeviceHandle() noexcept
{
    if (m_hDevice != INVALID_HANDLE_VALUE) {
        CloseHandle(m_hDevice);
        m_hDevice = INVALID_HANDLE_VALUE;
    }
}

void NuddcAsioDriver::UnlockShmLocked() noexcept
{
    if (m_shmBase != nullptr && m_shmLockedBytes > 0U) {
        (void)VirtualUnlock(m_shmBase, m_shmLockedBytes);
        m_shmLockedBytes = 0U;
    }
    m_shmTouchedBytes = 0U;
}

void NuddcAsioDriver::EnsureShmActiveRangeLocked(size_t desiredBytes) noexcept
{
    if (m_shmBase == nullptr || m_shmTotalBytes == 0U) {
        return;
    }

    // Align up to 4096B page boundary and clamp to [Header, Total].
    size_t targetBytes = (desiredBytes < NUDDC_SHM_HEADER_BYTES)
        ? static_cast<size_t>(NUDDC_SHM_HEADER_BYTES)
        : desiredBytes;
    if (targetBytes > m_shmTotalBytes) {
        targetBytes = m_shmTotalBytes;
    } else {
        targetBytes = (targetBytes + 4095U) & ~static_cast<size_t>(4095U);
        if (targetBytes > m_shmTotalBytes) {
            targetBytes = m_shmTotalBytes;
        }
    }

    // Pre-touch ONLY newly active SHM pages on this non-RT thread so zero unfaulted
    // Prototype PTEs remain during playback while saving up to 75% working-set footprint
    // under compact rings (e.g., 132 KB @ 48 kHz vs 528 KB full 64k ring).
    if (targetBytes > m_shmTouchedBytes) {
        const volatile uint8_t* shmPages = m_shmBase;
        volatile uint8_t sink = 0U;
        for (size_t off = m_shmTouchedBytes; off < targetBytes; off += 4096U) {
            sink = shmPages[off];
        }
        (void)sink;
        m_shmTouchedBytes = targetBytes;
    }

    if (targetBytes <= m_shmLockedBytes) {
        return;
    }

    const size_t lockStart  = m_shmLockedBytes;
    const size_t deltaBytes = targetBytes - lockStart;
    constexpr SIZE_T kMaxSizeT = static_cast<SIZE_T>(-1);
    const SIZE_T expandStep =
        (deltaBytes <= (kMaxSizeT - kShmWsHeadroomBytes))
            ? (deltaBytes + kShmWsHeadroomBytes)
            : kShmWsExpandBytes;

    // Attempt VirtualLock FIRST without mutating host process working-set policy.
    // Only expand process working set if VirtualLock fails with ERROR_WORKING_SET_QUOTA
    // (avoids setting permanent QUOTA_LIMITS_HARDWS_MIN_ENABLE on RAM-caching players & DAWs).
    size_t newLockedBytes = lockStart;
    if (TryVirtualLockRangeWithQuotaFallback(
            m_shmBase + lockStart,
            static_cast<SIZE_T>(deltaBytes),
            expandStep)) {
        newLockedBytes = targetBytes;
    } else if (lockStart == 0U &&
               m_shmTotalBytes >= NUDDC_SHM_HEADER_BYTES &&
               VirtualLock(m_shmBase, NUDDC_SHM_HEADER_BYTES) != FALSE) {
        newLockedBytes = NUDDC_SHM_HEADER_BYTES;
    }

    if (newLockedBytes > lockStart) {
        AcquireSRWLockExclusive(&m_shmLock);
        m_shmLockedBytes = newLockedBytes;
        ReleaseSRWLockExclusive(&m_shmLock);
    }
}

bool NuddcAsioDriver::IsShmActiveRangeFullyLocked() const noexcept
{
    if (m_shmBase == nullptr || m_shmTotalBytes == 0U || m_ringCapacityFrames == 0U) {
        return false;
    }
    const size_t rawActiveBytes =
        static_cast<size_t>(NUDDC_SHM_HEADER_BYTES) +
        static_cast<size_t>(m_ringCapacityFrames) * static_cast<size_t>(NUDDC_FRAME_STRIDE_BYTES);
    const size_t requiredBytes = (rawActiveBytes > m_shmTotalBytes)
        ? m_shmTotalBytes
        : rawActiveBytes;
    return (requiredBytes >= NUDDC_SHM_HEADER_BYTES) && (m_shmLockedBytes >= requiredBytes);
}

void NuddcAsioDriver::CloseNotifyEvent() noexcept
{
    if (m_hNotifyEvent != nullptr) {
        CloseHandle(m_hNotifyEvent);
        m_hNotifyEvent = nullptr;
    }
}

void NuddcAsioDriver::CloseEvents() noexcept
{
    CloseNotifyEvent();
    AcquireSRWLockExclusive(&m_shmLock);
    if (m_hIoCancelEvent != nullptr) {
        CloseHandle(m_hIoCancelEvent);
        m_hIoCancelEvent = nullptr;
    }
    ReleaseSRWLockExclusive(&m_shmLock);
    if (m_hPanelWatcherCancelEvent != nullptr) {
        CloseHandle(m_hPanelWatcherCancelEvent);
        m_hPanelWatcherCancelEvent = nullptr;
    }
}

void NuddcAsioDriver::FreeDoubleBuffers(bool releaseBackingVa) noexcept
{
    for (int ch = 0; ch < 2; ++ch) {
        m_channelBuffers[ch][0] = nullptr;
        m_channelBuffers[ch][1] = nullptr;
        m_channelActive[ch].store(false, std::memory_order_release);
    }
    if (releaseBackingVa) {
        m_doubleBuf.ReleaseAndFree();
        m_persistentPins.Release();
    } else {
        // Keep 192 KB backing VA and persistent object/.text pins alive across
        // disposeBuffers() -> createBuffers() rate switches (0 TLB Shootdown IPIs,
        // 0 PE re-parse/VirtualUnlock/VirtualLock churn) while releasing buffer lock.
        m_doubleBuf.ReleaseActiveKeepVa();
    }
    m_doubleBufNeedsZero.store(false, std::memory_order_release);
    m_bufferSize.store(0U, std::memory_order_release);
}

void NuddcAsioDriver::ReleaseStreamAndReopenHandle() noexcept
{
    // Caller guarantees m_lifecycleLock is held and worker thread is stopped/joined.
    // Stop any Control Panel watcher BEFORE clearing m_callbacks so it can never observe
    // torn callback pointers.
    m_bufferGen.fetch_add(1ULL, std::memory_order_acq_rel);
    StopPanelWatcherLocked();

    // Hold exclusive SRWLOCK across VirtualUnlock, clearing SHM pointers, AND closing
    // the device handle (which triggers EvtFileCleanup unmap) so concurrent
    // getSamplePosition() readers can never dereference unmapped shared memory pages.
    AcquireSRWLockExclusive(&m_shmLock);
    UnlockShmLocked();
    m_shmBase            = nullptr;
    m_shmHeader          = nullptr;
    m_ringBase           = nullptr;
    m_ringCapacityFrames = 0U;
    m_shmTotalBytes      = 0U;
    CloseDeviceHandle();
    ReleaseSRWLockExclusive(&m_shmLock);

    m_streamOpened       = false;
    m_buffersCreated     = false;
    m_needsFormatReapply = false;
    m_useTimeInfo        = false;
    m_hostSupportsLatenciesChanged.store(false, std::memory_order_release);
    m_hostSupportsResetRequest.store(false, std::memory_order_release);
    m_hostFollowedPreferredBuf  = false;
    m_lastRateResetReqTargetBuf = 0U;
    m_callbacks          = {};

    FreeDoubleBuffers(/*releaseBackingVa=*/false);
    // Keep m_hIoCancelEvent open until Shutdown() so concurrent
    // SignalPendingIoCancel() calls on MTA hosts never race with CloseHandle.
    CloseNotifyEvent();

    if (!m_initialized.load(std::memory_order_acquire) || !OpenDeviceHandle()) {
        m_initialized.store(false, std::memory_order_release);
        FreeDoubleBuffers(/*releaseBackingVa=*/true);
    }
}

void NuddcAsioDriver::Shutdown() noexcept
{
    m_resetGen.fetch_add(1ULL, std::memory_order_acq_rel);
    m_bufferGen.fetch_add(1ULL, std::memory_order_acq_rel);
    SignalPendingIoCancel();
    ScopedCriticalSection lock(m_lifecycleLock);

    StopPanelWatcherLocked();

    if (m_running.load(std::memory_order_acquire) ||
        m_workerThread.IsRunning() ||
        m_workerThread.HasThreadHandle()) {
        (void)stop();
    } else if (m_streamOpened && m_hDevice != INVALID_HANDLE_VALUE) {
        DWORD bytesReturned = 0;
        (void)DeviceIoControl(m_hDevice,
                              IOCTL_NUDDC_STOP,
                              nullptr,
                              0U,
                              nullptr,
                              0U,
                              &bytesReturned,
                              nullptr);
        if (m_shmHeader != nullptr) {
            ShmStoreRelease32(&m_shmHeader->Producer.ProducerFlags, 0U);
        }
    }

    AcquireSRWLockExclusive(&m_shmLock);
    UnlockShmLocked();
    m_shmBase            = nullptr;
    m_shmHeader          = nullptr;
    m_ringBase           = nullptr;
    m_ringCapacityFrames = 0U;
    m_shmTotalBytes      = 0U;
    CloseDeviceHandle();
    ReleaseSRWLockExclusive(&m_shmLock);

    m_streamOpened       = false;
    m_buffersCreated     = false;
    m_needsFormatReapply = false;
    m_initialized.store(false, std::memory_order_release);
    m_useTimeInfo        = false;
    m_hostSupportsLatenciesChanged.store(false, std::memory_order_release);
    m_hostSupportsResetRequest.store(false, std::memory_order_release);
    m_hostFollowedPreferredBuf  = false;
    m_lastRateResetReqTargetBuf = 0U;
    m_callbacks          = {};
    m_devicePath[0]      = L'\0';

    FreeDoubleBuffers(/*releaseBackingVa=*/true);
    CloseEvents();
}

bool NuddcAsioDriver::QueryCaps() noexcept
{
    if (m_hDevice == INVALID_HANDLE_VALUE) {
        return false;
    }

    NUDDC_CAPS_OUT caps{};
    DWORD bytesReturned = 0;
    if (DeviceIoControl(m_hDevice,
                        IOCTL_NUDDC_GET_CAPS,
                        nullptr,
                        0U,
                        &caps,
                        static_cast<DWORD>(sizeof(caps)),
                        &bytesReturned,
                        nullptr) == FALSE) {
        SetErrorMessage("IOCTL_NUDDC_GET_CAPS failed (err=%lu)", GetLastError());
        return false;
    }
    if (bytesReturned < sizeof(NUDDC_CAPS_OUT)) {
        SetErrorMessage("IOCTL_NUDDC_GET_CAPS short reply (%lu B)", bytesReturned);
        return false;
    }
    if (caps.AbiVersion != NUDDC_ABI_VERSION) {
        SetErrorMessage("ABI mismatch: driver=0x%08X dll=0x%08X",
                        caps.AbiVersion, NUDDC_ABI_VERSION);
        return false;
    }

    m_supportedRatesMask = caps.SupportedRatesMask;
    uint32_t lockDelay = kDefaultLockDelay;

    const uint32_t altCount = (std::min)(caps.AltCapCount, static_cast<uint32_t>(NUDDC_MAX_ALT_CAPS));
    for (uint32_t i = 0; i < altCount; ++i) {
        if (caps.AltCaps[i].FormatTag == NUDDC_FMT_PCM_S32LE &&
            caps.AltCaps[i].LockDelayUnits == 2U &&
            caps.AltCaps[i].LockDelayValue > 0U) {
            lockDelay = caps.AltCaps[i].LockDelayValue;
            break;
        }
    }
    m_lockDelaySamples.store(lockDelay, std::memory_order_release);

    return true;
}

bool NuddcAsioDriver::QueryStatsBestEffortLocked(NUDDC_STATS_OUT& outStats) const noexcept
{
    if (m_hDevice == INVALID_HANDLE_VALUE) {
        return false;
    }

    NUDDC_STATS_IN in{};
    in.Flags = 0U;
    DWORD bytesReturned = 0;
    if (DeviceIoControl(m_hDevice,
                        IOCTL_NUDDC_GET_STATS,
                        &in,
                        static_cast<DWORD>(sizeof(in)),
                        &outStats,
                        static_cast<DWORD>(sizeof(outStats)),
                        &bytesReturned,
                        nullptr) == FALSE) {
        return false;
    }
    return bytesReturned >= sizeof(NUDDC_STATS_OUT);
}

bool NuddcAsioDriver::QueryStatsBestEffort(NUDDC_STATS_OUT& outStats) const noexcept
{
    AcquireSRWLockShared(&m_shmLock);
    const bool ok = QueryStatsBestEffortLocked(outStats);
    ReleaseSRWLockShared(&m_shmLock);
    return ok;
}

void NuddcAsioDriver::ApplyStatsTuningToCache(const NUDDC_STATS_OUT& stats,
                                              uint32_t sampleRateHz,
                                              uint32_t* outUrbMs,
                                              uint32_t* outQueueCount) noexcept
{
    const uint32_t urbMs = ClampAsioUrbMsForRate(stats.CurrentTuning.UrbMs, sampleRateHz);
    const uint32_t queue = ClampAsioQueueCountForRate(stats.CurrentTuning.UrbQueueCount, sampleRateHz);
    const uint32_t batch = NUDDC_ASIO_BATCH_CODE_TO_MULT(
        NUDDC_EXT_GET_BATCH_CODE(stats.CurrentTuning.ExtFlags));
    m_cachedUrbMs.store(urbMs, std::memory_order_relaxed);
    m_cachedQueueCount.store(queue, std::memory_order_relaxed);
    m_cachedBatchMult.store(batch, std::memory_order_relaxed);
    if (outUrbMs != nullptr) {
        *outUrbMs = urbMs;
    }
    if (outQueueCount != nullptr) {
        *outQueueCount = queue;
    }
}

bool NuddcAsioDriver::SyncCachedTuningFromStats(uint32_t sampleRateHz,
                                                bool clampCachedOnFailure,
                                                uint32_t* outUrbMs,
                                                uint32_t* outQueueCount) noexcept
{
    NUDDC_STATS_OUT stats{};
    if (QueryStatsBestEffort(stats)) {
        ApplyStatsTuningToCache(stats, sampleRateHz, outUrbMs, outQueueCount);
        return true;
    }
    if (clampCachedOnFailure) {
        const uint32_t urbMs = ClampAsioUrbMsForRate(
            m_cachedUrbMs.load(std::memory_order_relaxed), sampleRateHz);
        const uint32_t queue = ClampAsioQueueCountForRate(
            m_cachedQueueCount.load(std::memory_order_relaxed), sampleRateHz);
        m_cachedUrbMs.store(urbMs, std::memory_order_relaxed);
        m_cachedQueueCount.store(queue, std::memory_order_relaxed);
        if (outUrbMs != nullptr) {
            *outUrbMs = urbMs;
        }
        if (outQueueCount != nullptr) {
            *outQueueCount = queue;
        }
    }
    return false;
}

void NuddcAsioDriver::SyncCachedTuningFromShmOrStats(uint32_t sampleRateHz,
                                                     bool clampCachedOnFailure,
                                                     uint32_t* outUrbMs,
                                                     uint32_t* outQueueCount) noexcept
{
    if (m_shmHeader != nullptr) {
        const uint32_t shmUrb    = ShmLoadAcquire32(&m_shmHeader->Consumer.ActiveUrbMs);
        const uint32_t shmQueue  = ShmLoadAcquire32(&m_shmHeader->Consumer.ActiveQueueCount);
        const uint32_t shmPacked = ShmLoadAcquire32(&m_shmHeader->Consumer.RequestedSimdMode);
        if (shmUrb >= NUDDC_MIN_URB_MS && shmUrb <= NUDDC_MAX_URB_MS &&
            shmQueue >= NUDDC_MIN_QUEUE_COUNT && shmQueue <= NUDDC_MAX_QUEUE_COUNT) {
            const uint32_t urbMs = ClampAsioUrbMsForRate(shmUrb, sampleRateHz);
            const uint32_t queue = ClampAsioQueueCountForRate(shmQueue, sampleRateHz);
            m_cachedUrbMs.store(urbMs, std::memory_order_relaxed);
            m_cachedQueueCount.store(queue, std::memory_order_relaxed);
            m_cachedBatchMult.store(
                NUDDC_ASIO_BATCH_CODE_TO_MULT(NUDDC_SHM_UNPACK_BATCH_CODE(shmPacked)),
                std::memory_order_relaxed);
            if (outUrbMs != nullptr) {
                *outUrbMs = urbMs;
            }
            if (outQueueCount != nullptr) {
                *outQueueCount = queue;
            }
            return;
        }
    }
    (void)SyncCachedTuningFromStats(sampleRateHz, clampCachedOnFailure, outUrbMs, outQueueCount);
}

bool NuddcAsioDriver::ApplyFormatToKernel(uint32_t sampleRateHz,
                                          uint32_t bufferFrames,
                                          DWORD* outLastError) noexcept
{
    if (outLastError != nullptr) {
        *outLastError = ERROR_SUCCESS;
    }
    if (m_hDevice == INVALID_HANDLE_VALUE) {
        if (outLastError != nullptr) {
            *outLastError = ERROR_INVALID_HANDLE;
        }
        return false;
    }

    NUDDC_SET_FORMAT_IN fmt{};
    fmt.SampleRateHz     = sampleRateHz;
    fmt.FormatTag        = NUDDC_FMT_PCM_S32LE;
    fmt.AsioBufferFrames = bufferFrames;
    fmt.Flags            = NUDDC_SET_FORMAT_FLAG_COMPACT_RING;

    DWORD bytesReturned = 0;
    DWORD err           = ERROR_SUCCESS;
    if (!DeviceIoControlRetryBusy(m_hDevice,
                                  IOCTL_NUDDC_SET_FORMAT,
                                  &fmt,
                                  static_cast<DWORD>(sizeof(fmt)),
                                  nullptr,
                                  0U,
                                  m_hIoCancelEvent,
                                  m_cancelPendingIo,
                                  bytesReturned,
                                  err)) {
        if (outLastError != nullptr) {
            *outLastError = err;
        }
        m_needsFormatReapply = true;
        if (err == ERROR_OPERATION_ABORTED) {
            SetErrorMessage("ASIO format configuration cancelled");
        } else if (err == ERROR_BUSY) {
            SetErrorMessage("%s", kWasapiBusyErrorMsg);
        } else if (err == ERROR_NOT_READY) {
            SetErrorMessage("Clock unlock at %u Hz (verify NU-DDC USB input is selected)",
                            sampleRateHz);
        } else {
            SetErrorMessage("IOCTL_NUDDC_SET_FORMAT(%u Hz) failed (err=%lu)",
                            sampleRateHz, err);
        }
        return false;
    }

    if (m_cancelPendingIo.load(std::memory_order_acquire)) {
        if (outLastError != nullptr) {
            *outLastError = ERROR_OPERATION_ABORTED;
        }
        m_needsFormatReapply = true;
        SetErrorMessage("ASIO format configuration cancelled");
        return false;
    }

    // Sync active logical ring capacity from kernel SHM metadata (compact ring opt-in).
    // Pre-touch & VirtualLock ONLY the active compact prefix [0 .. Header + RingCap*8),
    // dynamically expanding if a later setSampleRate() enlarges the logical ring.
    uint32_t activeRingCap = NUDDC_RING_CAPACITY_FRAMES;
    AcquireSRWLockExclusive(&m_shmLock);
    if (m_shmHeader != nullptr) {
        const uint32_t activeCap = m_shmHeader->Meta.RingCapacityFrames;
        if (activeCap >= 4096U &&
            activeCap <= NUDDC_RING_CAPACITY_FRAMES &&
            (activeCap & (activeCap - 1U)) == 0U) {
            m_ringCapacityFrames = activeCap;
        }
        activeRingCap = m_ringCapacityFrames;
    }
    ReleaseSRWLockExclusive(&m_shmLock);

    if (m_shmBase != nullptr) {
        const size_t activeShmBytes =
            static_cast<size_t>(NUDDC_SHM_HEADER_BYTES) +
            static_cast<size_t>(activeRingCap) * static_cast<size_t>(NUDDC_FRAME_STRIDE_BYTES);
        EnsureShmActiveRangeLocked(activeShmBytes);
    }

    // Read ASIO-clamped ActiveUrbMs / ActiveQueueCount directly from SHM populated by
    // IOCTL_NUDDC_SET_FORMAT (eliminating a redundant IOCTL_NUDDC_GET_STATS syscall on
    // every stream open / rate change; fall back to GET_STATS only if SHM is unavailable).
    SyncCachedTuningFromShmOrStats(sampleRateHz, true);

    m_needsFormatReapply = false;
    return true;
}

uint32_t NuddcAsioDriver::ResolveSupportedRateHz(ASIOSampleRate rate) const noexcept
{
    // IEEE-754 range comparison rejects NaN, +/-Inf, <= 0, and out-of-range rates without <cmath>.
    if (!(rate >= 44099.5 && rate <= 384000.5)) {
        return 0U;
    }

    const uint32_t capMask = (m_supportedRatesMask != 0U)
        ? m_supportedRatesMask
        : NUDDC_RATE_MASK_V1_ALL;

    for (const auto& entry : kSupportedRatesV1) {
        const double diff = rate - static_cast<double>(entry.rateHz);
        if (diff > -0.5 && diff < 0.5) {
            if ((capMask & entry.capBit) != 0U) {
                return entry.rateHz;
            }
            return 0U;
        }
    }
    return 0U;
}

void NuddcAsioDriver::ResolveEffectiveAsioUrbAndQueue(uint32_t sampleRateHz,
                                                      uint32_t& outUrbMs,
                                                      uint32_t& outQueueCount,
                                                      uint32_t* outBatchMult,
                                                      uint32_t* outRingCap) const noexcept
{
    uint32_t urbMs      = ClampAsioUrbMsForRate(m_cachedUrbMs.load(std::memory_order_relaxed), sampleRateHz);
    uint32_t queueCount = ClampAsioQueueCountForRate(m_cachedQueueCount.load(std::memory_order_relaxed), sampleRateHz);
    uint32_t batchMult  = NormalizeAsioBatchMultiplier(m_cachedBatchMult.load(std::memory_order_relaxed));
    uint32_t ringCap    = NUDDC_RING_CAPACITY_FRAMES;
    bool     gotFromShm = false;

    // Hold shared SRWLOCK across SHM read (when streaming) or GET_STATS IOCTL (when stopped)
    // so concurrent MTA ReleaseStreamAndReopenHandle()/Shutdown() cannot close m_hDevice or
    // unmap m_shmHeader underneath us.
    AcquireSRWLockShared(&m_shmLock);
    if (m_ringCapacityFrames > 0U) {
        ringCap = m_ringCapacityFrames;
    }
    if (m_shmHeader != nullptr && m_running.load(std::memory_order_acquire)) {
        const uint32_t activeUrb = ShmLoadAcquire32(&m_shmHeader->Consumer.ActiveUrbMs);
        if (activeUrb >= NUDDC_MIN_URB_MS && activeUrb <= NUDDC_MAX_URB_MS) {
            urbMs      = activeUrb;
            gotFromShm = true;
        }
        const uint32_t activeQueue = ShmLoadAcquire32(&m_shmHeader->Consumer.ActiveQueueCount);
        if (activeQueue >= NUDDC_MIN_QUEUE_COUNT && activeQueue <= NUDDC_MAX_QUEUE_COUNT) {
            queueCount = activeQueue;
        }
        const uint32_t packedMode = ShmLoadAcquire32(&m_shmHeader->Consumer.RequestedSimdMode);
        batchMult = NUDDC_ASIO_BATCH_CODE_TO_MULT(NUDDC_SHM_UNPACK_BATCH_CODE(packedMode));
    }
    if (!gotFromShm) {
        NUDDC_STATS_OUT stats{};
        if (QueryStatsBestEffortLocked(stats)) {
            urbMs      = ClampAsioUrbMsForRate(stats.CurrentTuning.UrbMs, sampleRateHz);
            queueCount = ClampAsioQueueCountForRate(stats.CurrentTuning.UrbQueueCount, sampleRateHz);
            batchMult  = NUDDC_ASIO_BATCH_CODE_TO_MULT(
                NUDDC_EXT_GET_BATCH_CODE(stats.CurrentTuning.ExtFlags));
        }
    }
    ReleaseSRWLockShared(&m_shmLock);

    outUrbMs      = urbMs;
    outQueueCount = queueCount;
    if (outBatchMult != nullptr) {
        *outBatchMult = batchMult;
    }
    if (outRingCap != nullptr) {
        *outRingCap = ringCap;
    }
}

uint32_t NuddcAsioDriver::ComputeUsbQueueFrames(uint32_t sampleRateHz) const noexcept
{
    uint32_t urbMs      = 8U;
    uint32_t queueCount = 3U;
    ResolveEffectiveAsioUrbAndQueue(sampleRateHz, urbMs, queueCount);

    const uint64_t usbFrames =
        (static_cast<uint64_t>(urbMs) *
         static_cast<uint64_t>(queueCount) *
         static_cast<uint64_t>(sampleRateHz)) / 1000ULL;
    return static_cast<uint32_t>(usbFrames);
}

// =========================================================================
// IASIO 21 Methods
// =========================================================================

// 1. init
ASIOBool NuddcAsioDriver::init(void* sysHandle)
{
    (void)sysHandle;

    if (m_workerThread.IsOnWorkerThread()) {
        SetErrorMessage("Re-entrant init() from ASIO callback thread is not allowed");
        return ASIOFalse;
    }

    ScopedCriticalSection lock(m_lifecycleLock);

    if (m_initialized.load(std::memory_order_acquire)) {
        Shutdown();
    }

    m_errorMessage[0] = '\0';
    m_cancelPendingIo.store(false, std::memory_order_release);

    bool dosHardError = false;
    if (!ProbeAndOpenNuddcDosDevice(dosHardError)) {
        if (dosHardError) {
            m_devicePath[0] = L'\0';
            return ASIOFalse;
        }
        // Cold fallback to dynamically loaded cfgmgr32.dll only on 0 live QueryDosDeviceW hits.
        if (!EnumerateDevicePath()) {
            return ASIOFalse;
        }
        if (!OpenDeviceHandle()) {
            m_devicePath[0] = L'\0';
            return ASIOFalse;
        }
    }
    if (!QueryCaps()) {
        AcquireSRWLockExclusive(&m_shmLock);
        CloseDeviceHandle();
        ReleaseSRWLockExclusive(&m_shmLock);
        m_devicePath[0] = L'\0';
        return ASIOFalse;
    }

    // Create manual-reset IOCTL retry cancel event once for the initialized lifetime
    // so SignalPendingIoCancel() never races with ReleaseStreamAndReopenHandle()
    // and never interrupts an active worker thread on a no-op setSampleRate().
    HANDLE hIoCancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (hIoCancel == nullptr) {
        const DWORD evtErr = GetLastError();
        SetErrorMessage("CreateEventW(cancel) failed (err=%lu)", evtErr);
        AcquireSRWLockExclusive(&m_shmLock);
        CloseDeviceHandle();
        ReleaseSRWLockExclusive(&m_shmLock);
        m_devicePath[0] = L'\0';
        return ASIOFalse;
    }
    AcquireSRWLockExclusive(&m_shmLock);
    if (m_hIoCancelEvent != nullptr) {
        CloseHandle(m_hIoCancelEvent);
    }
    m_hIoCancelEvent = hIoCancel;
    ReleaseSRWLockExclusive(&m_shmLock);

    // Initialize default sample rate and ASIO-unclamped tuning cache from live device stats.
    uint32_t initialRateHz = 44100U;
    m_cachedUrbMs.store(GetDefaultUrbMsForRate(44100U), std::memory_order_relaxed);
    m_cachedQueueCount.store(3U, std::memory_order_relaxed);
    m_cachedBatchMult.store(1U, std::memory_order_relaxed);

    NUDDC_STATS_OUT stats{};
    if (QueryStatsBestEffort(stats)) {
        if (stats.SampleRateHz != 0U &&
            ResolveSupportedRateHz(static_cast<double>(stats.SampleRateHz)) != 0U) {
            initialRateHz = stats.SampleRateHz;
        }
        ApplyStatsTuningToCache(stats, initialRateHz);
    }

    m_sampleRateHz.store(initialRateHz, std::memory_order_release);
    m_initialized.store(true, std::memory_order_release);
    return ASIOTrue;
}

// 2. getDriverName
void NuddcAsioDriver::getDriverName(char* name)
{
    CopyStringBounded(name, static_cast<size_t>(kASIODriverNameLength), kAsioDriverNameA);
}

// 3. getDriverVersion
ASIOInt32 NuddcAsioDriver::getDriverVersion()
{
    return kDriverVersion;
}

// 4. getErrorMessage
void NuddcAsioDriver::getErrorMessage(char* string)
{
    CopyStringBounded(string, static_cast<size_t>(kASIOErrorMessageLength), m_errorMessage);
}

// 5. start
ASIOError NuddcAsioDriver::start()
{
    if (m_workerThread.IsOnWorkerThread()) {
        SetErrorMessage("Re-entrant start() from ASIO callback thread is not allowed");
        return ASE_InvalidMode;
    }

    ScopedCriticalSection lock(m_lifecycleLock);

    if (!m_initialized.load(std::memory_order_acquire) || m_hDevice == INVALID_HANDLE_VALUE) {
        return ASE_NotPresent;
    }
    if (!m_buffersCreated || !m_streamOpened || m_shmHeader == nullptr || m_ringBase == nullptr) {
        return ASE_InvalidMode;
    }
    if (m_running.load(std::memory_order_acquire)) {
        if (m_workerThread.IsRunning()) {
            return ASE_OK;
        }
        // Worker exited asynchronously (e.g. kernel abort/sleep/error); clean up before restart.
        (void)stop();
    } else if (m_workerThread.HasThreadHandle()) {
        // Re-entrant stop() on the worker thread cleared m_running before releasing its thread handle.
        // Delegate to stop() (recursively re-entering m_lifecycleLock) so worker join, IOCTL_NUDDC_STOP,
        // and m_needsFormatReapply=true are never skipped on MTA start() vs worker stop() races.
        (void)stop();
    }

    if (!m_initialized.load(std::memory_order_acquire) ||
        !m_buffersCreated || !m_streamOpened ||
        m_shmHeader == nullptr || m_ringBase == nullptr ||
        m_hDevice == INVALID_HANDLE_VALUE) {
        return ASE_InvalidMode;
    }

    // If a prior re-entrant stop() skipped zeroing m_doubleBufBase on the worker thread,
    // clear it now (after worker join and BEFORE interleaving Buffer B) so stale audio
    // from the aborted session can never burst into the USB output ring.
    if (m_doubleBufNeedsZero.exchange(false, std::memory_order_acq_rel)) {
        m_doubleBuf.ZeroActive();
    }

    m_cancelPendingIo.store(false, std::memory_order_release);
    if (m_hIoCancelEvent != nullptr) {
        ResetEvent(m_hIoCancelEvent);
    }

    // If stop() returned IF 1 to Alt Setting 0 and the host restarts without disposeBuffers(),
    // re-select Alt 1 & verify clock lock before starting the Isoch URB engine.
    const uint32_t rateHz    = m_sampleRateHz.load(std::memory_order_acquire);
    const uint32_t bufFrames = m_bufferSize.load(std::memory_order_acquire);
    bool statsFresh = false;
    if (m_needsFormatReapply) {
        DWORD fmtErr = ERROR_SUCCESS;
        if (!ApplyFormatToKernel(rateHz, bufFrames, &fmtErr)) {
            return (fmtErr == ERROR_BUSY || fmtErr == ERROR_OPERATION_ABORTED)
                ? ASE_NotPresent
                : ASE_HWMalfunction;
        }
        statsFresh = true;
    }

    if (m_cancelPendingIo.load(std::memory_order_acquire)) {
        SetErrorMessage("ASIO start cancelled");
        return ASE_NotPresent;
    }

    // 1. Read ASIO-clamped ActiveUrbMs / ActiveQueueCount directly from kernel-published SHM
    //    (0 extra GET_STATS syscall on fresh createBuffers() -> start()); fall back to GET_STATS
    //    only if SHM fields are uninitialized.
    uint32_t effectiveUrbMs      = ClampAsioUrbMsForRate(m_cachedUrbMs.load(std::memory_order_relaxed), rateHz);
    uint32_t effectiveQueueCount = ClampAsioQueueCountForRate(m_cachedQueueCount.load(std::memory_order_relaxed), rateHz);
    if (!statsFresh) {
        SyncCachedTuningFromShmOrStats(rateHz, false, &effectiveUrbMs, &effectiveQueueCount);
    }

    const uint32_t packedMode   = ShmLoadAcquire32(&m_shmHeader->Consumer.RequestedSimdMode);
    const uint32_t reqSimd      = NUDDC_SHM_UNPACK_SIMD_MODE(packedMode);
    const uint32_t reqBatchMult = NUDDC_ASIO_BATCH_CODE_TO_MULT(NUDDC_SHM_UNPACK_BATCH_CODE(packedMode));
    m_cachedBatchMult.store(reqBatchMult, std::memory_order_relaxed);

    const RingWatermarks wm     = ComputeRingWatermarks(bufFrames,
                                                        effectiveUrbMs,
                                                        rateHz,
                                                        m_ringCapacityFrames,
                                                        effectiveQueueCount,
                                                        reqBatchMult);
    const uint32_t targetFill   = wm.targetFill;
    const uint32_t lowWaterMark = wm.lowWaterMark;
    const uint32_t queueFrames  = static_cast<uint32_t>(
        (static_cast<uint64_t>(effectiveUrbMs) *
         static_cast<uint64_t>(effectiveQueueCount) *
         static_cast<uint64_t>(rateHz) + 999ULL) / 1000ULL) + 8U;
    const uint32_t desiredPreroll =
        ((std::max)(targetFill, queueFrames + lowWaterMark) + 7U) & ~7U;
    const uint32_t halfRing     = (m_ringCapacityFrames / 2U) & ~7U;
    const uint32_t maxPreroll   = (m_ringCapacityFrames > bufFrames * 2U)
        ? halfRing
        : (std::min)(bufFrames & ~7U, halfRing);
    const uint32_t prerollFrames = (std::min)(desiredPreroll, maxPreroll);

    const uint32_t silenceWord = (m_shmHeader->Meta.FormatTag == NUDDC_FMT_PCM_S32LE)
        ? NUDDC_SILENCE_WORD_PCM
        : m_shmHeader->Meta.SilenceWord;
    const StereoInterleaveFn initInterleaveFn = ResolvePcmS32InterleaverForMode(reqSimd);

    // Per ASIO 2.2 spec, interleave host pre-filled Buffer B (index 1) into the tail of
    // prerollFrames (all-zero silence for hosts that don't pre-fill; lossless for hosts that do).
    if (m_shmHeader->Meta.FormatTag == NUDDC_FMT_PCM_S32LE) {
        const uint32_t prefillFrames  = (std::min)(bufFrames, prerollFrames);
        const uint32_t leadingSilence = prerollFrames - prefillFrames;
        if (leadingSilence > 0U) {
            WriteSilenceToRingForMode(m_ringBase,
                                      m_ringCapacityFrames,
                                      0ULL,
                                      leadingSilence,
                                      silenceWord,
                                      reqSimd);
        }
        if (prefillFrames > 0U) {
            WriteInterleavedToRing(initInterleaveFn,
                                   m_ringBase,
                                   m_ringCapacityFrames,
                                   static_cast<uint64_t>(leadingSilence),
                                   m_channelBuffers[0][1],
                                   m_channelBuffers[1][1],
                                   prefillFrames);
        }
    } else {
        WriteSilenceToRingForMode(m_ringBase,
                                  m_ringCapacityFrames,
                                  0ULL,
                                  prerollFrames,
                                  silenceWord,
                                  reqSimd);
    }

    ShmStoreRelease32(&m_shmHeader->Producer.NotifyThreshold, lowWaterMark);
    ShmStoreRelease64(&m_shmHeader->Producer.ProducerBlocksDone, 0ULL);
    ShmStoreRelease32(&m_shmHeader->Producer.ProducerFlags, NUDDC_PROD_FLAG_PRIMED);
    ShmStoreRelease64(&m_shmHeader->Producer.WriteFrameIndex, static_cast<uint64_t>(prerollFrames));

    ResetEvent(m_hNotifyEvent);

    // 2. Start kernel Isoch OUT (EP 0x01) + Feedback IN (EP 0x81) URB engine.
    DWORD bytesReturned = 0;
    DWORD startErr      = ERROR_SUCCESS;
    if (!DeviceIoControlRetryBusy(m_hDevice,
                                  IOCTL_NUDDC_START,
                                  nullptr,
                                  0U,
                                  nullptr,
                                  0U,
                                  m_hIoCancelEvent,
                                  m_cancelPendingIo,
                                  bytesReturned,
                                  startErr)) {
        ShmStoreRelease32(&m_shmHeader->Producer.ProducerFlags, 0U);
        ShmStoreRelease64(&m_shmHeader->Producer.WriteFrameIndex, 0ULL);
        if (startErr == ERROR_OPERATION_ABORTED) {
            SetErrorMessage("ASIO start cancelled");
            return ASE_NotPresent;
        }
        if (startErr == ERROR_BUSY) {
            m_needsFormatReapply = true;
            SetErrorMessage("%s", kWasapiBusyErrorMsg);
            return ASE_NotPresent;
        }
        SetErrorMessage("IOCTL_NUDDC_START failed (err=%lu)", startErr);
        return ASE_HWMalfunction;
    }

    // If stop()/disposeBuffers()/Shutdown() arrived concurrently while IOCTL_NUDDC_START
    // was completing, halt the kernel engine immediately instead of leaking a running stream.
    if (m_cancelPendingIo.load(std::memory_order_acquire)) {
        DWORD stopBytes = 0;
        (void)DeviceIoControl(m_hDevice, IOCTL_NUDDC_STOP, nullptr, 0U, nullptr, 0U, &stopBytes, nullptr);
        ShmStoreRelease32(&m_shmHeader->Producer.ProducerFlags, 0U);
        ShmStoreRelease64(&m_shmHeader->Producer.WriteFrameIndex, 0ULL);
        m_needsFormatReapply = true;
        SetErrorMessage("ASIO start cancelled");
        return ASE_NotPresent;
    }

    // 3. Read post-IOCTL_NUDDC_START Consumer.ActiveUrbMs/ActiveQueueCount, reset monotonic
    //    position tracker, and launch Pro Audio MMCSS worker thread (public default: auto CPU
    //    scheduling). Start() publishes m_running=true right before ResumeThread() so neither
    //    getSamplePosition() nor the first bufferSwitch() can race with startup.
    uint32_t postStartUrbMs = ShmLoadAcquire32(&m_shmHeader->Consumer.ActiveUrbMs);
    if (postStartUrbMs < NUDDC_MIN_URB_MS || postStartUrbMs > NUDDC_MAX_URB_MS) {
        postStartUrbMs = effectiveUrbMs;
    }
    uint32_t postStartQueueCount = ShmLoadAcquire32(&m_shmHeader->Consumer.ActiveQueueCount);
    if (postStartQueueCount < NUDDC_MIN_QUEUE_COUNT || postStartQueueCount > NUDDC_MAX_QUEUE_COUNT) {
        postStartQueueCount = effectiveQueueCount;
    }
    m_cachedUrbMs.store(postStartUrbMs, std::memory_order_relaxed);
    m_cachedQueueCount.store(postStartQueueCount, std::memory_order_relaxed);

    m_workerThread.ResetPositionTracking();

    // Advance reset generation and snapshot active buffer generation for this stream run so
    // any stale detached notifier or post-disposeBuffers() prefBuf check self-cancels cleanly.
    const uint64_t streamResetGen = m_resetGen.fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
    m_activeStreamResetGen.store(streamResetGen, std::memory_order_release);
    m_activeStreamBufGen.store(m_bufferGen.load(std::memory_order_acquire), std::memory_order_release);

    const bool hostSupportsLatencies = m_hostSupportsLatenciesChanged.load(std::memory_order_acquire);
    const bool hostSupportsReset     = m_hostSupportsResetRequest.load(std::memory_order_acquire);
    const bool noMmcssOptIn          = QueryNoMmcssDedicatedCoreOptIn();
    if (noMmcssOptIn && !IsProcessHardWsMinEnabled()) {
        // Opt-in ONLY: ensure QUOTA_LIMITS_HARDWS_MIN_ENABLE is armed so B-1 Guard #5 passes
        // on non-elevated Windows 10/11 processes whose VirtualLock fit within existing quota.
        // Default (opt-in OFF) never mutates host WorkingSet policy (preserves M4 quota fallback).
        (void)TryExpandProcessWorkingSet(0U);
    }

    MmcssThreadConfig cfg{};
    cfg.shmHeader                 = m_shmHeader;
    cfg.ringBase                  = m_ringBase;
    cfg.ringCapacityFrames        = m_ringCapacityFrames;
    cfg.asioBufferFrames          = bufFrames;
    cfg.sampleRateHz              = rateHz;
    cfg.initialUrbMs              = postStartUrbMs;
    cfg.initialQueueCount         = postStartQueueCount;
    cfg.hNotifyEvent              = m_hNotifyEvent;
    cfg.channelBuffers[0][0]      = m_channelBuffers[0][0];
    cfg.channelBuffers[0][1]      = m_channelBuffers[0][1];
    cfg.channelBuffers[1][0]      = m_channelBuffers[1][0];
    cfg.channelBuffers[1][1]      = m_channelBuffers[1][1];
    cfg.callbacks                 = m_callbacks;
    cfg.useTimeInfo               = m_useTimeInfo;
    cfg.notifyLatenciesChanged    = hostSupportsLatencies;
    cfg.interleaveFn              = initInterleaveFn;
    cfg.initialWriteFrameIndex    = static_cast<uint64_t>(prerollFrames);
    cfg.onUnexpectedKernelStop    = &NuddcAsioDriver::OnUnexpectedKernelStopThunk;
    cfg.unexpectedStopCtx         = this;
    cfg.onLatenciesChanged        = hostSupportsLatencies ? &NuddcAsioDriver::OnLatenciesChangedThunk : nullptr;
    cfg.latenciesChangedCtx       = this;
    cfg.onCheckPrefBufChange      = hostSupportsReset ? &NuddcAsioDriver::OnPrefBufCheckThunk : nullptr;
    cfg.prefBufCheckCtx           = this;
    cfg.onWorkerExitFinal         = &NuddcAsioDriver::DeferredDestroyTrampoline;
    cfg.workerExitCtx             = this;
    cfg.externalRunningFlag       = &m_running;
    cfg.noMmcssDedicatedCoreOptIn = noMmcssOptIn;
    cfg.memoryPinned              = m_doubleBuf.IsLocked() && IsShmActiveRangeFullyLocked();

    if (!m_workerThread.Start(cfg)) {
        m_running.store(false, std::memory_order_release);
        DWORD stopBytes = 0;
        (void)DeviceIoControl(m_hDevice, IOCTL_NUDDC_STOP, nullptr, 0U, nullptr, 0U, &stopBytes, nullptr);
        ShmStoreRelease32(&m_shmHeader->Producer.ProducerFlags, 0U);
        ShmStoreRelease64(&m_shmHeader->Producer.WriteFrameIndex, 0ULL);
        m_needsFormatReapply = true;
        SetErrorMessage("Failed to create MMCSS audio worker thread");
        return ASE_HWMalfunction;
    }

    return ASE_OK;
}

// 6. stop
ASIOError NuddcAsioDriver::stop()
{
    const bool onWorkerThread = m_workerThread.IsOnWorkerThread();

    // Cancel-Before-Lock: invalidate any pending detached reset notifier and wake any
    // 400ms ERROR_BUSY retry immediately before acquiring m_lifecycleLock.
    m_resetGen.fetch_add(1ULL, std::memory_order_acq_rel);
    SignalPendingIoCancel();

    if (onWorkerThread) {
        // Re-entrant stop() from inside bufferSwitch(): never self-join and never block
        // on a peer thread holding m_lifecycleLock while waiting for this worker to exit.
        m_doubleBufNeedsZero.store(true, std::memory_order_release);
        m_running.store(false, std::memory_order_release);
        m_workerThread.RequestAsyncStop();
        m_workerThread.ResetPositionTracking();

        bool gotLock = false;
        while (!m_stoppingWorker.load(std::memory_order_acquire)) {
            if (TryEnterCriticalSection(&m_lifecycleLock) != FALSE) {
                gotLock = true;
                break;
            }
            SwitchToThread();
        }
        if (!gotLock) {
            // Peer thread is already stopping/joining this worker and will issue IOCTL_NUDDC_STOP.
            return ASE_OK;
        }
        if (!m_initialized.load(std::memory_order_acquire)) {
            LeaveCriticalSection(&m_lifecycleLock);
            return ASE_NotPresent;
        }
        m_running.store(false, std::memory_order_release);
        if (m_hDevice != INVALID_HANDLE_VALUE) {
            DWORD bytesReturned = 0;
            (void)DeviceIoControl(m_hDevice,
                                  IOCTL_NUDDC_STOP,
                                  nullptr,
                                  0U,
                                  nullptr,
                                  0U,
                                  &bytesReturned,
                                  nullptr);
        }
        if (m_shmHeader != nullptr) {
            ShmStoreRelease32(&m_shmHeader->Producer.ProducerFlags, 0U);
        }
        m_needsFormatReapply = true;
        LeaveCriticalSection(&m_lifecycleLock);
        return ASE_OK;
    }

    ScopedCriticalSection lock(m_lifecycleLock);
    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }

    if (!m_running.load(std::memory_order_acquire) &&
        !m_workerThread.IsRunning() &&
        !m_workerThread.HasThreadHandle()) {
        if (m_doubleBufNeedsZero.exchange(false, std::memory_order_acq_rel)) {
            m_doubleBuf.ZeroActive();
        }
        return ASE_OK;
    }

    // Join worker thread BEFORE returning so no bufferSwitch callback can fire after stop().
    m_running.store(false, std::memory_order_release);
    m_stoppingWorker.store(true, std::memory_order_release);
    m_workerThread.Stop();
    m_stoppingWorker.store(false, std::memory_order_release);
    m_workerThread.ResetPositionTracking();

    if (m_hDevice != INVALID_HANDLE_VALUE) {
        DWORD bytesReturned = 0;
        (void)DeviceIoControl(m_hDevice,
                              IOCTL_NUDDC_STOP,
                              nullptr,
                              0U,
                              nullptr,
                              0U,
                              &bytesReturned,
                              nullptr);
    }

    if (m_shmHeader != nullptr) {
        ShmStoreRelease32(&m_shmHeader->Producer.ProducerFlags, 0U);
    }

    // Zero host double buffers after worker joins so a subsequent start() without host
    // pre-fill never replays stale audio from the stopped session (while still allowing
    // hosts to pre-fill buffer B between stop() and the next start()).
    m_doubleBuf.ZeroActive();
    m_doubleBufNeedsZero.store(false, std::memory_order_release);

    // Kernel IOCTL_NUDDC_STOP returns IF 1 to Alt 0; re-apply format if host restarts directly.
    m_needsFormatReapply = true;
    return ASE_OK;
}

// 7. getChannels
ASIOError NuddcAsioDriver::getChannels(ASIOInt32* numInputChannels, ASIOInt32* numOutputChannels)
{
    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }
    if (numInputChannels != nullptr) {
        *numInputChannels = 0;
    }
    if (numOutputChannels != nullptr) {
        *numOutputChannels = static_cast<ASIOInt32>(NUDDC_CHANNELS);
    }
    return ASE_OK;
}

// 8. getLatencies
ASIOError NuddcAsioDriver::getLatencies(ASIOInt32* inputLatency, ASIOInt32* outputLatency)
{
    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }

    const uint32_t rateHz    = m_sampleRateHz.load(std::memory_order_acquire);
    const uint32_t activeBuf = m_bufferSize.load(std::memory_order_acquire);
    const uint32_t bufFrames = (activeBuf > 0U)
        ? activeBuf
        : GetPreferredBufferSizeForRate(rateHz);

    uint32_t urbMs      = 8U;
    uint32_t queueCount = 3U;
    uint32_t batchMult  = 1U;
    uint32_t ringCap    = NUDDC_RING_CAPACITY_FRAMES;
    ResolveEffectiveAsioUrbAndQueue(rateHz, urbMs, queueCount, &batchMult, &ringCap);

    const RingWatermarks wm = ComputeRingWatermarks(bufFrames, urbMs, rateHz, ringCap, queueCount, batchMult);
    const uint32_t ringLatency = (std::max)(wm.targetFill, bufFrames + wm.lowWaterMark);
    const uint32_t usbFrames   = static_cast<uint32_t>(
        (static_cast<uint64_t>(urbMs) *
         static_cast<uint64_t>(queueCount) *
         static_cast<uint64_t>(rateHz)) / 1000ULL);

    if (inputLatency != nullptr) {
        *inputLatency = 0;
    }
    if (outputLatency != nullptr) {
        *outputLatency = static_cast<ASIOInt32>(
            ringLatency + usbFrames + m_lockDelaySamples.load(std::memory_order_acquire));
    }
    return ASE_OK;
}

// 9. getBufferSize
ASIOError NuddcAsioDriver::getBufferSize(ASIOInt32* minSize,
                                         ASIOInt32* maxSize,
                                         ASIOInt32* preferredSize,
                                         ASIOInt32* granularity)
{
    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }

    const uint32_t rateHz = m_sampleRateHz.load(std::memory_order_acquire);

    if (minSize != nullptr) {
        *minSize = static_cast<ASIOInt32>(NUDDC_ASIO_MIN_BUFFER_FRAMES);
    }
    if (maxSize != nullptr) {
        *maxSize = static_cast<ASIOInt32>(NUDDC_ASIO_MAX_BUFFER_FRAMES);
    }
    if (preferredSize != nullptr) {
        const uint32_t pref = GetPreferredBufferSizeForRate(rateHz);
        m_lastQueriedPrefBuf.store(pref, std::memory_order_release);
        *preferredSize = static_cast<ASIOInt32>(pref);
    }
    if (granularity != nullptr) {
        *granularity = kBufferGranularity;
    }
    return ASE_OK;
}

// 10. canSampleRate
ASIOError NuddcAsioDriver::canSampleRate(ASIOSampleRate sampleRate)
{
    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }
    return (ResolveSupportedRateHz(sampleRate) != 0U) ? ASE_OK : ASE_NoClock;
}

// 11. getSampleRate
ASIOError NuddcAsioDriver::getSampleRate(ASIOSampleRate* sampleRate)
{
    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }
    if (sampleRate == nullptr) {
        return ASE_InvalidParameter;
    }
    *sampleRate = static_cast<ASIOSampleRate>(m_sampleRateHz.load(std::memory_order_acquire));
    return ASE_OK;
}

// 12. setSampleRate
ASIOError NuddcAsioDriver::setSampleRate(ASIOSampleRate sampleRate)
{
    if (m_workerThread.IsOnWorkerThread()) {
        if (!m_initialized.load(std::memory_order_acquire)) {
            return ASE_NotPresent;
        }
        const uint32_t newRateHz = ResolveSupportedRateHz(sampleRate);
        if (newRateHz == 0U) {
            return ASE_NoClock;
        }
        return (newRateHz == m_sampleRateHz.load(std::memory_order_acquire)) ? ASE_OK : ASE_InvalidMode;
    }

    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }

    const uint32_t preNewRateHz = ResolveSupportedRateHz(sampleRate);
    if (preNewRateHz == 0U) {
        return ASE_NoClock;
    }

    // Cancel-Before-Lock: wake any 400ms ERROR_BUSY retry ONLY when the requested rate
    // actually changes, so a concurrent MTA same-rate no-op never aborts start()/createBuffers().
    if (preNewRateHz != m_sampleRateHz.load(std::memory_order_acquire)) {
        SignalPendingIoCancel();
    }
    ScopedCriticalSection lock(m_lifecycleLock);

    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }

    const uint32_t newRateHz = ResolveSupportedRateHz(sampleRate);
    if (newRateHz == 0U) {
        return ASE_NoClock;
    }

    const uint32_t curRateHz = m_sampleRateHz.load(std::memory_order_acquire);
    if (m_running.load(std::memory_order_acquire) ||
        m_workerThread.IsRunning() ||
        m_workerThread.HasThreadHandle()) {
        if (m_workerThread.IsRunning()) {
            return (newRateHz == curRateHz) ? ASE_OK : ASE_InvalidMode;
        }
        (void)stop();
    }

    // If stream ownership has already been acquired via createBuffers(), push the new rate
    // immediately to Clock Source 41 + IF 1 Alt 1 (skipping redundant EP0 traffic when
    // the exact rate is already programmed and active). Otherwise defer IOCTL_NUDDC_SET_FORMAT
    // until createBuffers() opens the stream (matches hosts that call setSampleRate first).
    if (m_streamOpened) {
        if (!m_needsFormatReapply && newRateHz == curRateHz) {
            return ASE_OK;
        }
        m_cancelPendingIo.store(false, std::memory_order_release);
        if (m_hIoCancelEvent != nullptr) {
            ResetEvent(m_hIoCancelEvent);
        }
        const uint32_t activeBuf = m_bufferSize.load(std::memory_order_acquire);
        const uint32_t bufFrames = (activeBuf > 0U)
            ? activeBuf
            : GetPreferredBufferSizeForRate(newRateHz);
        DWORD fmtErr = ERROR_SUCCESS;
        if (!ApplyFormatToKernel(newRateHz, bufFrames, &fmtErr)) {
            return (fmtErr == ERROR_BUSY || fmtErr == ERROR_OPERATION_ABORTED)
                ? ASE_NotPresent
                : ASE_NoClock;
        }
    } else {
        (void)SyncCachedTuningFromStats(newRateHz, true);
    }

    m_sampleRateHz.store(newRateHz, std::memory_order_release);

    // If buffers are already allocated under a rate-adaptive PreferredBufferFrames mode
    // (Auto / Harmonic / Harmonic-Long), the host followed our preferred size, and the new
    // rate recommends a different block size, asynchronously request kAsioResetRequest so
    // hosts that cache getBufferSize() across rate switches cleanly reconfigure buffers.
    if (m_buffersCreated &&
        m_hostSupportsResetRequest.load(std::memory_order_acquire) &&
        m_callbacks.asioMessage != nullptr) {
        const uint32_t prefRegVal = ReadPreferredBufferRegRaw();
        uint32_t       newRecBuf  = 0U;
        if (ShouldRequestResetOnRateChange(prefRegVal,
                                           curRateHz,
                                           newRateHz,
                                           m_bufferSize.load(std::memory_order_acquire),
                                           m_hostFollowedPreferredBuf,
                                           newRecBuf) &&
            newRecBuf != m_lastRateResetReqTargetBuf) {
            m_lastRateResetReqTargetBuf = newRecBuf;
            LaunchAsyncBufferResetNotifier(
                m_callbacks.asioMessage,
                m_bufferGen.load(std::memory_order_acquire));
        }
    }

    // Do NOT invoke sampleRateDidChange synchronously for host-initiated setSampleRate();
    // sampleRateDidChange is reserved for asynchronous external clock changes only.
    return ASE_OK;
}

// 13. getClockSources
ASIOError NuddcAsioDriver::getClockSources(ASIOClockSource* clocks, ASIOInt32* numSources)
{
    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }
    if (numSources == nullptr) {
        return ASE_InvalidParameter;
    }

    if (clocks != nullptr && *numSources >= 1) {
        clocks[0].index             = 0;
        clocks[0].associatedChannel = -1;
        clocks[0].associatedGroup   = -1;
        clocks[0].isCurrentSource   = ASIOTrue;
        CopyStringBounded(clocks[0].name,
                          static_cast<size_t>(kASIOClockSourceNameLength),
                          "NU-DDC Internal/10MHz Async");
    }

    *numSources = 1;
    return ASE_OK;
}

// 14. setClockSource
ASIOError NuddcAsioDriver::setClockSource(ASIOInt32 reference)
{
    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }
    return (reference == 0) ? ASE_OK : ASE_InvalidParameter;
}

// 15. getSamplePosition
#if defined(_MSC_VER)
#if !defined(_DEBUG)
#pragma optimize("s", off)
#pragma optimize("t", on)
#endif
#pragma code_seg(".text$01hot")
#endif
ASIOError NuddcAsioDriver::getSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp)
{
    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }
    if (sPos == nullptr || tStamp == nullptr) {
        return ASE_InvalidParameter;
    }

    // Acquire shared SRWLOCK so disposeBuffers() cannot unmap m_shmHeader concurrently.
    // Never acquires m_lifecycleLock -> zero deadlock with stop()/disposeBuffers().
    AcquireSRWLockShared(&m_shmLock);
    if (m_running.load(std::memory_order_acquire) && m_shmHeader != nullptr) {
        const uint32_t streamState = ShmLoadAcquire32(&m_shmHeader->Consumer.StreamState);
        const bool streamAborted =
            (streamState != NUDDC_STATE_RUNNING ||
             !m_workerThread.IsRunning());
        const uint32_t rateHz       = m_sampleRateHz.load(std::memory_order_acquire);
        const TimingSnapshot timing = m_workerThread.ReadInterpolatedPosition(m_shmHeader, rateHz);
        ReleaseSRWLockShared(&m_shmLock);
        AssignAsioSamples(*sPos, timing.samplePosition);
        AssignAsioTimeStamp(*tStamp, timing.systemTimeNs);
        return streamAborted ? ASE_SPNotAdvancing : ASE_OK;
    }
    ReleaseSRWLockShared(&m_shmLock);

    AssignAsioSamples(*sPos, 0ULL);
    AssignAsioTimeStamp(*tStamp, QueryNowNanoseconds());
    return ASE_OK;
}
#if defined(_MSC_VER)
#pragma code_seg()
#if !defined(_DEBUG)
#pragma optimize("t", off)
#pragma optimize("s", on)
#endif
#endif

// 16. getChannelInfo
ASIOError NuddcAsioDriver::getChannelInfo(ASIOChannelInfo* info)
{
    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }
    if (info == nullptr) {
        return ASE_InvalidParameter;
    }
    if (info->isInput != ASIOFalse ||
        info->channel < 0 ||
        info->channel >= static_cast<ASIOInt32>(NUDDC_CHANNELS)) {
        return ASE_InvalidParameter;
    }

    info->isActive     = m_channelActive[info->channel].load(std::memory_order_acquire) ? ASIOTrue : ASIOFalse;
    info->channelGroup = 0;
    info->type         = ASIOSTInt32LSB;
    CopyStringBounded(info->name,
                      static_cast<size_t>(kASIOChannelInfoNameLength),
                      (info->channel == 0) ? "NU-DDC Out L" : "NU-DDC Out R");
    return ASE_OK;
}

// 17. createBuffers
ASIOError NuddcAsioDriver::createBuffers(ASIOBufferInfo* bufferInfos,
                                         ASIOInt32 numChannels,
                                         ASIOInt32 bufferSize,
                                         ASIOCallbacks* callbacks)
{
    if (m_workerThread.IsOnWorkerThread()) {
        SetErrorMessage("Re-entrant createBuffers() from ASIO callback thread is not allowed");
        return ASE_InvalidMode;
    }

    ScopedCriticalSection lock(m_lifecycleLock);

    if (!m_initialized.load(std::memory_order_acquire) || m_hDevice == INVALID_HANDLE_VALUE) {
        return ASE_NotPresent;
    }
    if (bufferInfos == nullptr || callbacks == nullptr ||
        (callbacks->bufferSwitch == nullptr && callbacks->bufferSwitchTimeInfo == nullptr)) {
        return ASE_InvalidParameter;
    }
    if (numChannels < 1 || numChannels > static_cast<ASIOInt32>(NUDDC_CHANNELS)) {
        return ASE_InvalidMode;
    }
    if (bufferSize < static_cast<ASIOInt32>(NUDDC_ASIO_MIN_BUFFER_FRAMES) ||
        bufferSize > static_cast<ASIOInt32>(NUDDC_ASIO_MAX_BUFFER_FRAMES)) {
        return ASE_InvalidMode;
    }

    // Validate requested channel list (output-only, channels 0..1, no duplicates).
    bool requestedCh[2] = { false, false };
    for (ASIOInt32 i = 0; i < numChannels; ++i) {
        if (bufferInfos[i].isInput != ASIOFalse) {
            return ASE_InvalidMode;
        }
        const ASIOInt32 ch = bufferInfos[i].channelNum;
        if (ch < 0 || ch >= static_cast<ASIOInt32>(NUDDC_CHANNELS) || requestedCh[ch]) {
            return ASE_InvalidMode;
        }
        requestedCh[ch] = true;
    }

    // Cleanly tear down any previously created buffers first; NEVER ignore failure
    // (leaving m_streamOpened == true while closing m_hNotifyEvent would corrupt the handle).
    if (m_buffersCreated || m_streamOpened) {
        const ASIOError dispErr = disposeBuffers();
        if (dispErr != ASE_OK) {
            return dispErr;
        }
        if (!m_initialized.load(std::memory_order_acquire) || m_hDevice == INVALID_HANDLE_VALUE) {
            return ASE_NotPresent;
        }
    }

    m_cancelPendingIo.store(false, std::memory_order_release);

    // 1. Create auto-reset kernel NotifyEvent and ensure manual-reset IoCancel event exists.
    CloseNotifyEvent();
    m_hNotifyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (m_hIoCancelEvent == nullptr) {
        HANDLE hIoCancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        AcquireSRWLockExclusive(&m_shmLock);
        if (m_hIoCancelEvent == nullptr && hIoCancel != nullptr) {
            m_hIoCancelEvent = hIoCancel;
            hIoCancel = nullptr;
        }
        ReleaseSRWLockExclusive(&m_shmLock);
        if (hIoCancel != nullptr) {
            CloseHandle(hIoCancel);
        }
    }
    if (m_hNotifyEvent == nullptr || m_hIoCancelEvent == nullptr) {
        CloseNotifyEvent();
        SetErrorMessage("CreateEventW failed (err=%lu)", GetLastError());
        return ASE_NoMemory;
    }
    ResetEvent(m_hIoCancelEvent);

    // 2. Open stream & map section-backed Zero-Copy shared ring into host process space.
    NUDDC_OPEN_STREAM_IN openIn{};
    openIn.AbiVersion        = NUDDC_ABI_VERSION;
    openIn.Flags             = 0U;
    openIn.NotifyEventHandle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(m_hNotifyEvent));

    NUDDC_OPEN_STREAM_OUT openOut{};
    DWORD bytesReturned = 0;
    DWORD openErr       = ERROR_SUCCESS;
    if (!DeviceIoControlRetryBusy(m_hDevice,
                                  IOCTL_NUDDC_OPEN_STREAM,
                                  &openIn,
                                  static_cast<DWORD>(sizeof(openIn)),
                                  &openOut,
                                  static_cast<DWORD>(sizeof(openOut)),
                                  m_hIoCancelEvent,
                                  m_cancelPendingIo,
                                  bytesReturned,
                                  openErr)) {
        CloseNotifyEvent();
        if (openErr == ERROR_OPERATION_ABORTED) {
            SetErrorMessage("ASIO stream open cancelled");
            return ASE_NotPresent;
        }
        if (openErr == ERROR_BUSY) {
            SetErrorMessage("%s", kWasapiBusyErrorMsg);
            return ASE_NotPresent;
        }
        SetErrorMessage("IOCTL_NUDDC_OPEN_STREAM failed (err=%lu)", openErr);
        return (openErr == ERROR_ACCESS_DENIED || openErr == ERROR_SHARING_VIOLATION)
            ? ASE_NotPresent
            : ASE_HWMalfunction;
    }

    if (m_cancelPendingIo.load(std::memory_order_acquire)) {
        m_streamOpened = true;
        ReleaseStreamAndReopenHandle();
        SetErrorMessage("ASIO stream open cancelled");
        return ASE_NotPresent;
    }

    if (bytesReturned < sizeof(NUDDC_OPEN_STREAM_OUT) ||
        openOut.ShmUserVa == 0ULL ||
        openOut.ShmTotalBytes < NUDDC_SHM_TOTAL_BYTES ||
        openOut.RingOffsetBytes != NUDDC_SHM_HEADER_BYTES ||
        !IsPowerOfTwo(openOut.RingCapacityFrames)) {
        m_streamOpened = true;
        ReleaseStreamAndReopenHandle();
        SetErrorMessage("Invalid shared memory parameters from kernel");
        return ASE_HWMalfunction;
    }

#if defined(_M_IX86)
    if ((openOut.ShmUserVa >> 32) != 0ULL) {
        m_streamOpened = true;
        ReleaseStreamAndReopenHandle();
        SetErrorMessage("64-bit SHM VA out of 32-bit WoW64 address range");
        return ASE_HWMalfunction;
    }
#endif

    const size_t shmTotalBytes = static_cast<size_t>(openOut.ShmTotalBytes);
    AcquireSRWLockExclusive(&m_shmLock);
    m_shmBase            = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(openOut.ShmUserVa));
    m_shmHeader          = reinterpret_cast<NUDDC_SHM_HEADER*>(m_shmBase);
    m_ringBase           = NUDDC_SHM_RING_FRAMES_S32(m_shmHeader);
    m_ringCapacityFrames = openOut.RingCapacityFrames;
    m_shmTotalBytes      = shmTotalBytes;
    m_shmLockedBytes     = 0U;
    m_shmTouchedBytes    = 0U;
    ReleaseSRWLockExclusive(&m_shmLock);
    m_streamOpened       = true;

    if (m_shmHeader->Meta.Magic != NUDDC_ABI_MAGIC ||
        m_shmHeader->Meta.AbiVersion != NUDDC_ABI_VERSION) {
        ReleaseStreamAndReopenHandle();
        SetErrorMessage("Shared memory header magic/version mismatch");
        return ASE_HWMalfunction;
    }

    // 3. Configure hardware sample rate (Clock Source 41) & select IF 1 Alt 1 (PCM 32-bit).
    //    ApplyFormatToKernel() immediately pre-touches & locks [0 .. activeShmBytes) contiguously
    //    (including Page 0 header), avoiding a redundant 4 KB VirtualLock syscall here.
    const uint32_t rateHz = m_sampleRateHz.load(std::memory_order_acquire);
    DWORD fmtErr = ERROR_SUCCESS;
    if (!ApplyFormatToKernel(rateHz, static_cast<uint32_t>(bufferSize), &fmtErr)) {
        ReleaseStreamAndReopenHandle();
        if (fmtErr == ERROR_OPERATION_ABORTED) {
            SetErrorMessage("ASIO format configuration cancelled");
            return ASE_NotPresent;
        }
        if (fmtErr == ERROR_BUSY) {
            SetErrorMessage("%s", kWasapiBusyErrorMsg);
            return ASE_NotPresent;
        }
        return ASE_HWMalfunction;
    }

    if (m_cancelPendingIo.load(std::memory_order_acquire)) {
        ReleaseStreamAndReopenHandle();
        SetErrorMessage("ASIO buffer creation cancelled");
        return ASE_NotPresent;
    }

    // 4. Allocate a single contiguous VirtualAlloc block (64B-aligned slots) and pin it in
    //    physical RAM with best-effort VirtualLock (1..17 pages, well within non-admin quota)
    //    to eliminate soft page faults and minimize D-TLB footprint on the audio worker core.
    //    Insert a +128 B (2 cache lines, 64B-aligned) anti-4K-aliasing skew before channel 1
    //    so ch0[i] and ch1[i] never share identical (addr % 4096) offsets on modern x86 CPUs
    //    (eliminating MOB/L1d set conflicts at 512/1024/2048/4096-frame sizes).
    constexpr size_t kAnti4kAliasSkewBytes = 128U;
    const size_t rawBufBytes   = static_cast<size_t>(bufferSize) * sizeof(int32_t);
    const size_t strideBytes   = (rawBufBytes + 63U) & ~static_cast<size_t>(63U);
    size_t channelSkewBytes    = 0U;
    if (numChannels > 1) {
        channelSkewBytes = kAnti4kAliasSkewBytes;
        // Defensive guard against non-granularity sizes where (2*stride + 128) % 4096 == 0.
        if ((((strideBytes * 2U) + channelSkewBytes) & 4095U) == 0U) {
            channelSkewBytes += kAnti4kAliasSkewBytes;
        }
    }
    const size_t totalBufSlots = static_cast<size_t>(numChannels) * 2U;
    const size_t totalBytes    = strideBytes * totalBufSlots + channelSkewBytes;

    if (!m_doubleBuf.Acquire(totalBytes)) {
        const DWORD allocErr = GetLastError();
        ReleaseStreamAndReopenHandle();
        SetErrorMessage("VirtualAlloc failed for ASIO double buffers (err=%lu)", allocErr);
        return ASE_NoMemory;
    }
    void* const basePtr = m_doubleBuf.Data();
    m_doubleBufNeedsZero.store(false, std::memory_order_release);

    // Pin our dedicated private page(s) for NuddcAsioDriver (`this`) and the DLL's
    // executable `.text` section (idempotent; kept across disposeBuffers() rate switches
    // and released on Shutdown(), device disconnect, or destruction).
    m_persistentPins.Acquire(this, sizeof(NuddcAsioDriver), DllGetModuleHandle());

    auto* slotBase    = static_cast<uint8_t*>(basePtr);
    size_t slotOffset = 0U;
    for (ASIOInt32 i = 0; i < numChannels; ++i) {
        if (i == 1) {
            slotOffset += channelSkewBytes;
        }
        const int ch = static_cast<int>(bufferInfos[i].channelNum);
        for (int idx = 0; idx < 2; ++idx) {
            auto* ptr = reinterpret_cast<int32_t*>(slotBase + slotOffset);
            slotOffset += strideBytes;
            m_channelBuffers[ch][idx] = ptr;
            bufferInfos[i].buffers[idx] = ptr;
        }
        m_channelActive[ch].store(true, std::memory_order_release);
    }

    const uint32_t curPrefRegVal    = ReadPreferredBufferRegRaw();
    const uint32_t resolvedPrefBuf  = ResolvePreferredBufferFramesForRate(curPrefRegVal, rateHz);
    const uint32_t lastQueriedPref  = m_lastQueriedPrefBuf.load(std::memory_order_acquire);
    const uint32_t chosenBufFrames  = static_cast<uint32_t>(bufferSize);

    m_bufferGen.fetch_add(1ULL, std::memory_order_acq_rel);
    m_bufferSize.store(chosenBufFrames, std::memory_order_release);
    m_lastObservedPrefBufRegVal.store(curPrefRegVal, std::memory_order_release);
    m_hostFollowedPreferredBuf  = (chosenBufFrames == resolvedPrefBuf) ||
                                  (lastQueriedPref != 0U && chosenBufFrames == lastQueriedPref);
    m_lastRateResetReqTargetBuf = 0U;
    m_callbacks      = *callbacks;
    m_buffersCreated = true;

    // 5. Negotiate bufferSwitchTimeInfo and optional host message selectors per ASIO 2.2 spec.
    m_useTimeInfo = false;
    bool supportsLatenciesChanged = false;
    bool supportsResetRequest     = false;
    if (m_callbacks.bufferSwitchTimeInfo != nullptr) {
        if (m_callbacks.bufferSwitch == nullptr) {
            m_useTimeInfo = true;
        } else if (m_callbacks.asioMessage != nullptr &&
                   m_callbacks.asioMessage(kAsioSupportsTimeInfo, 0, nullptr, nullptr) == 1) {
            m_useTimeInfo = true;
        }
    }
    if (m_callbacks.asioMessage != nullptr) {
        if (m_callbacks.asioMessage(kAsioSelectorSupported, kAsioLatenciesChanged, nullptr, nullptr) == 1) {
            supportsLatenciesChanged = true;
        }
        if (m_callbacks.asioMessage(kAsioSelectorSupported, kAsioResetRequest, nullptr, nullptr) == 1) {
            supportsResetRequest = true;
        }
    }
    m_hostSupportsLatenciesChanged.store(supportsLatenciesChanged, std::memory_order_release);
    m_hostSupportsResetRequest.store(supportsResetRequest, std::memory_order_release);

    return ASE_OK;
}

// 18. disposeBuffers
ASIOError NuddcAsioDriver::disposeBuffers()
{
    if (m_workerThread.IsOnWorkerThread()) {
        SetErrorMessage("Re-entrant disposeBuffers() from ASIO callback thread is not allowed");
        return ASE_InvalidMode;
    }

    // Cancel-Before-Lock: invalidate any pending detached reset notifier and interrupt
    // any in-flight 400ms ERROR_BUSY retry before acquiring m_lifecycleLock.
    m_resetGen.fetch_add(1ULL, std::memory_order_acq_rel);
    m_bufferGen.fetch_add(1ULL, std::memory_order_acq_rel);
    SignalPendingIoCancel();
    ScopedCriticalSection lock(m_lifecycleLock);

    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }

    if (!m_buffersCreated && !m_streamOpened) {
        return ASE_InvalidMode;
    }

    if (m_running.load(std::memory_order_acquire) ||
        m_workerThread.IsRunning() ||
        m_workerThread.HasThreadHandle()) {
        (void)stop();
    }

    ReleaseStreamAndReopenHandle();
    return ASE_OK;
}

// 19. controlPanel
ASIOError NuddcAsioDriver::controlPanel()
{
    if (m_workerThread.IsOnWorkerThread()) {
        SetErrorMessage("Re-entrant controlPanel() from ASIO callback thread is not allowed");
        return ASE_InvalidMode;
    }
    if (!m_initialized.load(std::memory_order_acquire)) {
        return ASE_NotPresent;
    }

    // Zero-resident / zero-UI-thread design: spawn external NuddcPanel.exe (which
    // enforces Single-Instance + ShowMe foreground activation) and return immediately.
    wchar_t panelPath[MAX_PATH * 2] = {};
    if (!ResolveControlPanelExePath(panelPath, sizeof(panelPath) / sizeof(panelPath[0]))) {
        SetErrorMessage("NuddcPanel.exe not found (re-run installer or launch C:\\Program Files\\NUDDC_Unofficial\\NuddcPanel.exe)");
        return ASE_NotPresent;
    }

    wchar_t workDir[MAX_PATH * 2] = {};
    const size_t workDirCap = sizeof(workDir) / sizeof(workDir[0]);
    const wchar_t* lastSlash = FindLastBackslashW(panelPath);
    if (lastSlash != nullptr) {
        const size_t dirLen = static_cast<size_t>(lastSlash - panelPath);
        if (dirLen > 0U && dirLen < workDirCap) {
            std::memcpy(workDir, panelPath, dirLen * sizeof(wchar_t));
            workDir[dirLen] = L'\0';
        }
    }

    wchar_t cmdLine[MAX_PATH * 2 + 4] = {};
    const size_t panelLen = WideLength(panelPath);
    if (panelLen == 0U || panelLen + 3U > (sizeof(cmdLine) / sizeof(cmdLine[0]))) {
        SetErrorMessage("NuddcPanel.exe path is too long");
        return ASE_NotPresent;
    }
    cmdLine[0] = L'"';
    std::memcpy(cmdLine + 1U, panelPath, panelLen * sizeof(wchar_t));
    cmdLine[1U + panelLen] = L'"';
    cmdLine[2U + panelLen] = L'\0';

    STARTUPINFOW        si{};
    PROCESS_INFORMATION pi{};
    si.cb = static_cast<DWORD>(sizeof(si));

    if (CreateProcessW(panelPath,
                       cmdLine,
                       nullptr,
                       nullptr,
                       FALSE,
                       NORMAL_PRIORITY_CLASS,
                       nullptr,
                       (workDir[0] != L'\0') ? workDir : nullptr,
                       &si,
                       &pi) == FALSE) {
        SetErrorMessage("Failed to launch NuddcPanel.exe (err=%lu)", GetLastError());
        return ASE_NotPresent;
    }

    CloseHandle(pi.hThread);

    // Watch HKCU\Software\NuddcUnofficial\PreferredBufferFrames while the panel is open
    // (and briefly after single-instance handoff) so DAWs supporting kAsioResetRequest
    // automatically adopt buffer size edits made in NuddcPanel.exe even when stopped.
    ScopedCriticalSection lock(m_lifecycleLock);
    if (m_buffersCreated &&
        m_hostSupportsResetRequest.load(std::memory_order_acquire) &&
        m_callbacks.asioMessage != nullptr) {
        StartPanelWatcherLocked(pi.hProcess, m_bufferGen.load(std::memory_order_acquire));
    } else {
        CloseHandle(pi.hProcess);
    }
    return ASE_OK;
}

// 20. future
ASIOError NuddcAsioDriver::future(ASIOInt32 selector, void* opt)
{
    switch (selector) {
    case kAsioCanTimeInfo:
        return ASE_SUCCESS;

    case kAsioCanTimeCode:
    case kAsioEnableTimeCodeRead:
    case kAsioDisableTimeCodeRead:
        return ASE_NotPresent;

    case kAsioGetInternalBufferSamples:
        if (opt == nullptr) {
            return ASE_InvalidParameter;
        } else {
            auto* info = static_cast<ASIOInternalBufferInfo*>(opt);
            const uint32_t rateHz = m_sampleRateHz.load(std::memory_order_acquire);
            info->inputSamples  = 0;
            info->outputSamples =
                static_cast<ASIOInt32>(
                    ComputeUsbQueueFrames(rateHz) + m_lockDelaySamples.load(std::memory_order_acquire));
            return ASE_SUCCESS;
        }

    // -------------------------------------------------------------------------
    // [v2 Reserved Hook] Native DSD I/O Format Negotiation (IF 1 Alt 2 RAW_DATA)
    // In v1 (PCM 44.1..384 kHz only), kASIOPCMFormat succeeds and kASIODSDFormat
    // is cleanly rejected with kASIOFormatInvalid per Sony/Steinberg DSD spec.
    // In v2, checking (m_caps.FeaturesFlags & NUDDC_FEAT_DSD_RAW_ALT_DETECTED)
    // enables kASIODSDFormat + PackDsdU32Be/Le + NUDDC_FMT_DSD_U32_BE/LE.
    // -------------------------------------------------------------------------
    case kAsioGetIoFormat:
        if (opt == nullptr) {
            return ASE_InvalidParameter;
        }
        static_cast<ASIOIoFormat*>(opt)->FormatType = kASIOPCMFormat;
        return ASE_SUCCESS;

    case kAsioCanDoIoFormat:
    case kAsioSetIoFormat:
        if (opt == nullptr) {
            return ASE_InvalidParameter;
        } else {
            auto* fmt = static_cast<ASIOIoFormat*>(opt);
            if (fmt->FormatType == kASIOPCMFormat) {
                return ASE_SUCCESS;
            }
            fmt->FormatType = kASIOFormatInvalid;
            return ASE_NotPresent;
        }

    default:
        return ASE_NotPresent;
    }
}

// 21. outputReady
#if defined(_MSC_VER)
#if !defined(_DEBUG)
#pragma optimize("s", off)
#pragma optimize("t", on)
#endif
#pragma code_seg(".text$01hot")
#endif
ASIOError NuddcAsioDriver::outputReady()
{
    m_workerThread.OnHostOutputReady();
    return ASE_OK;
}
#if defined(_MSC_VER)
#pragma code_seg()
#if !defined(_DEBUG)
#pragma optimize("", on)
#endif
#endif

} // namespace nuddc::asio
