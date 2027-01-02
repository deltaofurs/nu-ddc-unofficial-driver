/* SPDX-License-Identifier: GPL-3.0-only */
#include <windows.h>
#include <cfgmgr32.h>
#include <winioctl.h>

#include "ctl_core.h"

#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

#ifndef SYSTEM_CPU_SET_INFORMATION_PARKED
#define SYSTEM_CPU_SET_INFORMATION_PARKED 0x1U
#endif

namespace nuddc {

std::atomic<bool> g_cancelRequested{false};

namespace {

const GUID kNuddcDevInterfaceGuid = NUDDC_DEVINTERFACE_GUID_INIT;

SRWLOCK             g_cleanupGuardLock = SRWLOCK_INIT;
int                 g_cleanupGuardDepth = 0;
HANDLE              g_cleanupDoneEvent = nullptr;
std::atomic<HANDLE> g_cancelEvent{nullptr};

HANDLE EnsureManualEvent(std::atomic<HANDLE>& slot, BOOL initialState) noexcept {
    HANDLE existing = slot.load(std::memory_order_acquire);
    if (existing != nullptr) {
        return existing;
    }
    HANDLE created = CreateEventW(nullptr, TRUE, initialState, nullptr);
    if (created == nullptr) {
        return nullptr;
    }
    HANDLE expected = nullptr;
    if (!slot.compare_exchange_strong(expected, created, std::memory_order_acq_rel)) {
        CloseHandle(created);
        return expected;
    }
    return created;
}

std::string WideToUtf8Len(const wchar_t* wide, size_t len) {
    if (wide == nullptr || len == 0U) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide, static_cast<int>(len),
        nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string result(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide, static_cast<int>(len),
        result.data(), needed, nullptr, nullptr);
    return result;
}

bool EqI(const char* a, const char* b) noexcept {
    return _stricmp(a, b) == 0;
}

bool StartsWithI(const char* s, const char* prefix) noexcept {
    return _strnicmp(s, prefix, std::strlen(prefix)) == 0;
}

bool ParseToggleVal(const char* val,
                    const char* extraZero,
                    const char* extraOne,
                    uint32_t& outNum) noexcept {
    if (EqI(val, "0") || EqI(val, "off") || (extraZero != nullptr && EqI(val, extraZero))) {
        outNum = 0U;
        return true;
    }
    if (EqI(val, "1") || EqI(val, "on") || (extraOne != nullptr && EqI(val, extraOne))) {
        outNum = 1U;
        return true;
    }
    return false;
}

class RawHeapBuf {
public:
    RawHeapBuf() noexcept = default;
    ~RawHeapBuf() noexcept { Reset(); }
    RawHeapBuf(const RawHeapBuf&) = delete;
    RawHeapBuf& operator=(const RawHeapBuf&) = delete;

    void Reset() noexcept {
        if (ptr_ != nullptr) {
            HeapFree(GetProcessHeap(), 0U, ptr_);
            ptr_ = nullptr;
            bytes_ = 0U;
        }
    }

    __declspec(noinline) bool AllocZero(size_t byteCount) noexcept {
        Reset();
        if (byteCount == 0U) {
            return false;
        }
        ptr_ = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, byteCount);
        if (ptr_ == nullptr) {
            return false;
        }
        bytes_ = byteCount;
        return true;
    }

    void*  Data() const noexcept { return ptr_; }
    size_t SizeBytes() const noexcept { return bytes_; }

private:
    void*  ptr_   = nullptr;
    size_t bytes_ = 0U;
};

template <typename T>
struct HeapBuf {
    RawHeapBuf raw;

    void Reset() noexcept { raw.Reset(); }
    bool AllocZero(size_t count) noexcept {
        if (count == 0U || count > (static_cast<size_t>(-1) / sizeof(T))) {
            Reset();
            return false;
        }
        return raw.AllocZero(count * sizeof(T));
    }
    T*     Data() const noexcept { return static_cast<T*>(raw.Data()); }
    size_t Size() const noexcept { return raw.SizeBytes() / sizeof(T); }
    bool   Empty() const noexcept { return raw.Data() == nullptr; }
};

bool EnumeratePresentUsbDeviceIdsHeap(HeapBuf<wchar_t>& outMultiSz, ULONG& outChars) noexcept {
    outMultiSz.Reset();
    outChars = 0UL;

    for (uint32_t attempt = 0U; attempt < kCmListMaxRetries; ++attempt) {
        ULONG listChars = 0UL;
        CONFIGRET cr = CM_Get_Device_ID_List_SizeW(
            &listChars,
            L"USB",
            CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT);
        if (cr != CR_SUCCESS || !IsCmListSizeValid(listChars)) {
            return false;
        }
        if (listChars <= 1UL) {
            if (!outMultiSz.AllocZero(2U)) {
                return false;
            }
            outChars = 1UL;
            return true;
        }

        if (!outMultiSz.AllocZero(static_cast<size_t>(listChars) + 2U)) {
            return false;
        }
        cr = CM_Get_Device_ID_ListW(
            L"USB",
            outMultiSz.Data(),
            listChars,
            CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT);
        if (cr == CR_SUCCESS) {
            outMultiSz.Data()[static_cast<size_t>(listChars)] = L'\0';
            outMultiSz.Data()[static_cast<size_t>(listChars) + 1U] = L'\0';
            outChars = listChars;
            return true;
        }
        if (cr != CR_BUFFER_SMALL) {
            outMultiSz.Reset();
            return false;
        }
    }
    outMultiSz.Reset();
    return false;
}

void FormatAsioBatchSummaryCoreTo(StrBuf& out,
                                  const NUDDC_TUNING_PARAMS& tuning,
                                  uint32_t sampleRateHz,
                                  uint32_t bufFrames,
                                  uint32_t ringCap,
                                  const char* snapLabel) noexcept {
    const uint32_t batchCode = NUDDC_EXT_GET_BATCH_CODE(tuning.ExtFlags);
    const uint32_t reqMult   = NUDDC_ASIO_BATCH_CODE_TO_MULT(batchCode);
    if (reqMult <= 1U) {
        out.PutStr("1x");
        return;
    }
    if (sampleRateHz > 0U && bufFrames > 0U && ringCap > 0U) {
        uint32_t urbMs = tuning.EffectiveUrbMs;
        if (urbMs < NUDDC_MIN_URB_MS || urbMs > NUDDC_MAX_URB_MS) {
            urbMs = (tuning.UrbMs >= NUDDC_MIN_URB_MS && tuning.UrbMs <= NUDDC_MAX_URB_MS)
                ? tuning.UrbMs
                : ((sampleRateHz >= 705600U) ? 1U : ((sampleRateHz >= 352800U) ? 8U : 16U));
        }
        uint32_t queueCount = tuning.EffectiveQueueCount;
        if (queueCount < NUDDC_MIN_QUEUE_COUNT || queueCount > NUDDC_MAX_QUEUE_COUNT) {
            queueCount = (tuning.UrbQueueCount >= NUDDC_MIN_QUEUE_COUNT &&
                          tuning.UrbQueueCount <= NUDDC_MAX_QUEUE_COUNT)
                ? tuning.UrbQueueCount
                : 3U;
        }
        const uint32_t effMult = ComputeEffectiveAsioBatchMultiplier(
            bufFrames, urbMs, sampleRateHz, ringCap, queueCount, reqMult);
        if (effMult < reqMult) {
            out.PutU32(reqMult)
               .PutStr("x -> eff ")
               .PutU32(effMult)
               .PutStr("x (")
               .PutStr(snapLabel)
               .PutStr("; playback-only, DAW not recommended)");
            return;
        }
    }
    out.PutU32(reqMult).PutStr("x (playback-only; DAW not recommended)");
}

/* [RT6-1 / C2] Zero-DLL QueryDosDeviceW 2-pass discovery with single-CreateFileW direct open. */
bool TryFindAndOpenDeviceViaQueryDosDevice(uint32_t deviceIndex,
                                           DWORD access,
                                           HANDLE& outHandle,
                                           std::wstring& outPath,
                                           DWORD& outHardError) {
    outHandle    = INVALID_HANDLE_VALUE;
    outPath.clear();
    outHardError = ERROR_SUCCESS;

    static constexpr size_t kCapTiersChars[4] = {
        16384U,   /* 32 KiB */
        65536U,   /* 128 KiB */
        262144U,  /* 512 KiB */
        524288U   /* 1024 KiB */
    };

    HeapBuf<wchar_t> dosBuf;
    size_t usedCap      = 0U;
    size_t writtenChars = 0U;

    for (size_t tier = 0U; tier < 4U; ++tier) {
        const size_t capChars = kCapTiersChars[tier];
        if (!dosBuf.AllocZero(capChars)) {
            return false;
        }
        const DWORD res = QueryDosDeviceW(nullptr, dosBuf.Data(), static_cast<DWORD>(capChars));
        if (res > 0U) {
            usedCap      = capChars;
            writtenChars = (static_cast<size_t>(res) <= capChars) ? static_cast<size_t>(res) : capChars;
            dosBuf.Data()[usedCap - 1U] = L'\0';
            break;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_INSUFFICIENT_BUFFER) {
            return false;
        }
    }

    if (usedCap == 0U || writtenChars == 0U) {
        return false;
    }

    const size_t limit = (writtenChars <= usedCap) ? writtenChars : usedCap;
    uint64_t seenOffsets[64]{};
    size_t   seenCount = 0U;
    uint32_t liveIdx   = 0U;

    for (int pass = 0; pass < 2; ++pass) {
        size_t pos = 0U;
        while (pos < limit) {
            if (dosBuf.Data()[pos] == L'\0') {
                break;
            }
            size_t end = pos;
            while (end < limit && dosBuf.Data()[end] != L'\0') {
                ++end;
            }
            if (end >= limit) {
                break;
            }
            const size_t   entryPos = pos;
            const size_t   entryLen = end - pos;
            const wchar_t* entry    = dosBuf.Data() + entryPos;
            pos = end + 1U;

            if (entryLen == 0U ||
                !ContainsAsciiCaseInsensitiveLen(entry, entryLen, kNuddcDosDeviceGuidSuffix)) {
                continue;
            }
            const bool isPriority =
                ContainsAsciiCaseInsensitiveLen(entry, entryLen, kNuddcPriorityVidPid);
            if ((pass == 0 && !isPriority) || (pass == 1 && isPriority)) {
                continue;
            }
            if (!InsertSortedUniqueU64(seenOffsets, seenCount, 64U, static_cast<uint64_t>(entryPos))) {
                continue;
            }

            wchar_t candidate[512];
            if (4U + entryLen >= (sizeof(candidate) / sizeof(candidate[0]))) {
                continue;
            }
            candidate[0] = L'\\';
            candidate[1] = L'\\';
            candidate[2] = L'?';
            candidate[3] = L'\\';
            std::wmemcpy(candidate + 4U, entry, entryLen);
            candidate[4U + entryLen] = L'\0';

            HANDLE h = CreateFileW(
                candidate,
                access,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                if (liveIdx == deviceIndex) {
                    outHandle = h;
                    outPath.assign(candidate, 4U + entryLen);
                    return true;
                }
                CloseHandle(h);
                ++liveIdx;
                continue;
            }

            const DWORD openErr = GetLastError();
            if (IsNuddcAccessConflictError(openErr)) {
                if (liveIdx == deviceIndex) {
                    outHardError = openErr;
                    outPath.assign(candidate, 4U + entryLen);
                    return false;
                }
                ++liveIdx;
            }
            /* Stale/unplugged PnP symlink: skip and continue scanning. */
        }
    }
    return false;
}

/* Read-only probe to distinguish unplugged vs vendor/OEM driver vs Windows inbox vs stopped driver. */
std::string DiagnoseMissingInterface(uint32_t deviceIndex) {
    if (deviceIndex > 0U) {
        return FormatMissingInterfaceDiagnosis(deviceIndex, false, std::string());
    }

    HeapBuf<wchar_t> multiSz;
    ULONG listChars = 0UL;
    if (EnumeratePresentUsbDeviceIdsHeap(multiSz, listChars) && !multiSz.Empty() && listChars > 1UL) {
        std::vector<std::wstring> nuIds;
        if (CollectNuDdcParentUsbDeviceIdsW(multiSz.Data(), static_cast<size_t>(listChars), nuIds)) {
            for (const std::wstring& id : nuIds) {
                DEVINST devInst = 0;
                if (CM_Locate_DevNodeW(
                        &devInst,
                        const_cast<DEVINSTID_W>(id.c_str()),
                        CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
                    continue;
                }

                wchar_t svcBuf[128] = {};
                ULONG svcBytes = static_cast<ULONG>(sizeof(svcBuf) - sizeof(wchar_t));
                ULONG regType = 0UL;
                std::string serviceName = "none";
                if (CM_Get_DevNode_Registry_PropertyW(
                        devInst,
                        CM_DRP_SERVICE,
                        &regType,
                        svcBuf,
                        &svcBytes,
                        0UL) == CR_SUCCESS &&
                    svcBuf[0] != L'\0') {
                    svcBuf[(sizeof(svcBuf) / sizeof(svcBuf[0])) - 1U] = L'\0';
                    serviceName = WideToUtf8(svcBuf);
                }
                return FormatMissingInterfaceDiagnosis(deviceIndex, true, serviceName);
            }
        }
    }

    return FormatMissingInterfaceDiagnosis(deviceIndex, false, std::string());
}

}  // namespace

std::string WideToUtf8(const wchar_t* wide) {
    return (wide != nullptr) ? WideToUtf8Len(wide, std::wcslen(wide)) : std::string();
}

std::string WideToUtf8(const std::wstring& wide) {
    return WideToUtf8Len(wide.c_str(), wide.size());
}

bool ContainsAsciiCaseInsensitive(const wchar_t* haystack, const wchar_t* needle) noexcept {
    if (haystack == nullptr || needle == nullptr || *needle == L'\0') {
        return false;
    }
    for (const wchar_t* h = haystack; *h != L'\0'; ++h) {
        const wchar_t* a = h;
        const wchar_t* b = needle;
        while (*a != L'\0' && *b != L'\0') {
            wchar_t ca = *a;
            wchar_t cb = *b;
            if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
            if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
            if (ca != cb) {
                break;
            }
            ++a;
            ++b;
        }
        if (*b == L'\0') {
            return true;
        }
    }
    return false;
}

bool ParseUint32Strict(const char* text, uint32_t& outVal) noexcept {
    if (text == nullptr || text[0] == '\0' || !std::isdigit(static_cast<unsigned char>(text[0]))) {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    unsigned long long parsed = std::strtoull(text, &end, 10);
    if (errno == ERANGE || end == text || *end != '\0' || parsed > 0xFFFFFFFFULL) {
        return false;
    }
    outVal = static_cast<uint32_t>(parsed);
    return true;
}

/* =========================================================================
 * Lightweight Bounds-Checked Stack String Builder (Zero vsnprintf)
 * ========================================================================= */

StrBuf::StrBuf(char* buf, size_t cap) noexcept
    : buf_(nullptr), cap_(0U), len_(0U), truncated_(false) {
    Init(buf, cap);
}

void StrBuf::Init(char* buf, size_t cap) noexcept {
    buf_       = (buf != nullptr && cap > 0U) ? buf : nullptr;
    cap_       = (buf_ != nullptr) ? cap : 0U;
    len_       = 0U;
    truncated_ = false;
    if (buf_ != nullptr) {
        buf_[0] = '\0';
    }
}

void StrBuf::Reset() noexcept {
    len_       = 0U;
    truncated_ = false;
    if (buf_ != nullptr) {
        buf_[0] = '\0';
    }
}

StrBuf& StrBuf::PutChar(char c) noexcept {
    if (buf_ == nullptr || cap_ <= 1U || len_ >= cap_ - 1U) {
        truncated_ = true;
        return *this;
    }
    buf_[len_++] = c;
    buf_[len_]   = '\0';
    return *this;
}

StrBuf& StrBuf::PutStrLen(const char* s, size_t n) noexcept {
    if (s == nullptr || n == 0U) {
        return *this;
    }
    if (buf_ == nullptr || cap_ <= 1U || len_ >= cap_ - 1U) {
        truncated_ = true;
        return *this;
    }
    const size_t avail = (cap_ - 1U) - len_;
    size_t toCopy = n;
    if (toCopy > avail) {
        toCopy     = avail;
        truncated_ = true;
    }
    if (toCopy > 0U) {
        std::memcpy(buf_ + len_, s, toCopy);
        len_ += toCopy;
        buf_[len_] = '\0';
    }
    return *this;
}

StrBuf& StrBuf::PutStr(const char* s) noexcept {
    if (s == nullptr) {
        return *this;
    }
    return PutStrLen(s, std::strlen(s));
}

StrBuf& StrBuf::PutU64(uint64_t val) noexcept {
    char tmp[24]{};
    size_t pos = sizeof(tmp);
    do {
        if (pos == 0U) {
            break;
        }
        tmp[--pos] = static_cast<char>('0' + (val % 10ULL));
        val /= 10ULL;
    } while (val != 0ULL);
    return PutStrLen(tmp + pos, sizeof(tmp) - pos);
}

StrBuf& StrBuf::PutI64(int64_t val) noexcept {
    uint64_t mag = 0ULL;
    if (val < 0) {
        PutChar('-');
        /* Avoid signed overflow on INT64_MIN (-9223372036854775808). */
        mag = static_cast<uint64_t>(-(val + 1LL)) + 1ULL;
    } else {
        mag = static_cast<uint64_t>(val);
    }
    return PutU64(mag);
}

StrBuf& StrBuf::PutHex(uint64_t val, bool uppercase, uint32_t minWidth) noexcept {
    static constexpr char kLower[] = "0123456789abcdef";
    static constexpr char kUpper[] = "0123456789ABCDEF";
    const char* digits = uppercase ? kUpper : kLower;
    char tmp[24]{};
    size_t pos = sizeof(tmp);
    do {
        if (pos == 0U) {
            break;
        }
        tmp[--pos] = digits[val & 0xFULL];
        val >>= 4;
    } while (val != 0ULL);
    const size_t numDigits = sizeof(tmp) - pos;
    if (static_cast<size_t>(minWidth) > numDigits) {
        size_t padCount = static_cast<size_t>(minWidth) - numDigits;
        const size_t maxPad = (buf_ != nullptr && cap_ > 1U && len_ < cap_ - 1U)
                                  ? ((cap_ - 1U) - len_)
                                  : 0U;
        if (padCount > maxPad) {
            padCount   = maxPad;
            truncated_ = true;
        }
        if (padCount > 0U && buf_ != nullptr) {
            std::memset(buf_ + len_, '0', padCount);
            len_ += padCount;
            buf_[len_] = '\0';
        }
    }
    return PutStrLen(tmp + pos, numDigits);
}

StrBuf& StrBuf::PutFixed(double val, uint32_t fracDigits) noexcept {
    if (val != val) {
        return PutStr("nan");
    }
    const bool   neg    = (val < 0.0);
    const double absVal = neg ? -val : val;
    if (absVal > 1.0e12) {
        if (neg) {
            PutChar('-');
        }
        return PutStr("inf");
    }
    static constexpr uint64_t kPow10[7] = {
        1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL
    };
    const uint32_t digits  = (fracDigits > 6U) ? 6U : fracDigits;
    const uint64_t scale   = kPow10[digits];
    const double   scaledD = absVal * static_cast<double>(scale);
    uint64_t       scaled  = static_cast<uint64_t>(scaledD);
    const double   rem     = scaledD - static_cast<double>(scaled);
    if (rem > 0.5 || (rem == 0.5 && (scaled & 1ULL) != 0ULL)) {
        ++scaled;
    }
    if (neg && scaled != 0ULL) {
        PutChar('-');
    }
    const uint64_t intPart  = scaled / scale;
    const uint64_t fracPart = scaled % scale;
    PutU64(intPart);
    if (digits > 0U) {
        PutChar('.');
        char fbuf[8]{};
        uint64_t f = fracPart;
        for (uint32_t i = digits; i > 0U; --i) {
            fbuf[i - 1U] = static_cast<char>('0' + (f % 10ULL));
            f /= 10ULL;
        }
        PutStrLen(fbuf, static_cast<size_t>(digits));
    }
    return *this;
}

StrBuf& StrBuf::PutFixedX100(uint32_t valX100) noexcept {
    PutU32(valX100 / 100U);
    PutChar('.');
    const uint32_t frac = valX100 % 100U;
    PutChar(static_cast<char>('0' + (frac / 10U)));
    PutChar(static_cast<char>('0' + (frac % 10U)));
    return *this;
}

std::string StrBuf::ToString() const {
    return (buf_ != nullptr && len_ > 0U) ? std::string(buf_, len_) : std::string();
}

/* =========================================================================
 * Cooperative Ctrl+C & Console-Close Cleanup Guard
 * ========================================================================= */

void ResetCancelStateForTest() noexcept {
    g_cancelRequested.store(false, std::memory_order_release);
    HANDLE hEvt = g_cancelEvent.load(std::memory_order_acquire);
    if (hEvt != nullptr) {
        ResetEvent(hEvt);
    }
}

void SignalCancelRequested() noexcept {
    g_cancelRequested.store(true, std::memory_order_seq_cst);
    HANDLE hEvt = g_cancelEvent.load(std::memory_order_acquire);
    if (hEvt != nullptr) {
        SetEvent(hEvt);
    }
}

HANDLE GetCancelEventHandle() noexcept {
    HANDLE hEvt = EnsureManualEvent(
        g_cancelEvent,
        g_cancelRequested.load(std::memory_order_acquire) ? TRUE : FALSE);
    if (hEvt != nullptr && g_cancelRequested.load(std::memory_order_acquire)) {
        SetEvent(hEvt);
    }
    return hEvt;
}

void EnterCleanupGuard() noexcept {
    AcquireSRWLockExclusive(&g_cleanupGuardLock);
    if (g_cleanupDoneEvent == nullptr) {
        g_cleanupDoneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    if (g_cleanupGuardDepth == 0 && g_cleanupDoneEvent != nullptr) {
        ResetEvent(g_cleanupDoneEvent);
    }
    ++g_cleanupGuardDepth;
    ReleaseSRWLockExclusive(&g_cleanupGuardLock);
}

void LeaveCleanupGuard() noexcept {
    AcquireSRWLockExclusive(&g_cleanupGuardLock);
    if (g_cleanupGuardDepth > 0) {
        --g_cleanupGuardDepth;
        if (g_cleanupGuardDepth == 0 && g_cleanupDoneEvent != nullptr) {
            SetEvent(g_cleanupDoneEvent);
        }
    }
    ReleaseSRWLockExclusive(&g_cleanupGuardLock);
}

void WaitForCleanupGuard(DWORD timeoutMs) noexcept {
    HANDLE hDone = nullptr;
    AcquireSRWLockShared(&g_cleanupGuardLock);
    if (g_cleanupGuardDepth > 0) {
        hDone = g_cleanupDoneEvent;
    }
    ReleaseSRWLockShared(&g_cleanupGuardLock);
    if (hDone == nullptr) {
        return;
    }
    (void)WaitForSingleObject(hDone, timeoutMs);
}

/* =========================================================================
 * NuddcClient
 * ========================================================================= */

NuddcClient::~NuddcClient() {
    Close();
}

bool NuddcClient::IsDeviceDisconnectError(DWORD err) noexcept {
    switch (err) {
        case ERROR_DEVICE_NOT_CONNECTED:
        case ERROR_NO_SUCH_DEVICE:
        case ERROR_DEV_NOT_EXIST:
        case ERROR_GEN_FAILURE:
        case ERROR_BAD_COMMAND:
        case ERROR_FILE_NOT_FOUND:
        case ERROR_INVALID_HANDLE:
            return true;
        default:
            return false;
    }
}

bool NuddcClient::LastErrorWasDisconnect() const noexcept {
    return IsDeviceDisconnectError(lastWin32Error_);
}

std::string NuddcClient::FormatWin32Error(DWORD err) {
    LPWSTR msgBuf = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER |
                        FORMAT_MESSAGE_FROM_SYSTEM |
                        FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD len = FormatMessageW(
        flags, nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&msgBuf), 0, nullptr);
    StackBuf<64> prefix;
    prefix.PutStr("Win32 error ")
          .PutU32(static_cast<uint32_t>(err))
          .PutStr(" (0x")
          .PutHex(static_cast<uint64_t>(err), true)
          .PutChar(')');
    std::string out = prefix.ToString();
    if (len > 0 && msgBuf != nullptr) {
        std::wstring w(msgBuf, len);
        while (!w.empty() && (w.back() == L'\r' || w.back() == L'\n' || w.back() == L' ')) {
            w.pop_back();
        }
        out += ": ";
        out += WideToUtf8(w);
    }
    if (msgBuf != nullptr) {
        LocalFree(msgBuf);
    }
    return out;
}

bool NuddcClient::Open(uint32_t deviceIndex, bool writeAccess, std::string& outError) {
    Close();
    lastWin32Error_ = ERROR_SUCCESS;

    const DWORD access = writeAccess ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;

    /* [RT6-1 / C2] Try zero-DLL QueryDosDeviceW + single-CreateFileW direct open first
     * (keeps delay-loaded cfgmgr32.dll unloaded on the live hot path). */
    HANDLE       dosHandle = INVALID_HANDLE_VALUE;
    std::wstring dosPath;
    DWORD        dosHardErr = ERROR_SUCCESS;
    if (TryFindAndOpenDeviceViaQueryDosDevice(deviceIndex, access, dosHandle, dosPath, dosHardErr)) {
        handle_     = dosHandle;
        devicePath_ = WideToUtf8(dosPath);
        return true;
    }
    if (dosHardErr != ERROR_SUCCESS) {
        lastWin32Error_ = dosHardErr;
        outError = "CreateFileW(" + WideToUtf8(dosPath) + ") failed: " + FormatWin32Error(lastWin32Error_);
        if (IsDeviceDisconnectError(lastWin32Error_)) {
            outError += " [device disconnected or reset]";
        }
        return false;
    }

    /* Cold fallback to delay-loaded cfgmgr32.dll only on 0 live QueryDosDeviceW hits. */
    GUID ifaceGuid = kNuddcDevInterfaceGuid;
    HeapBuf<wchar_t> ifaceList;
    ULONG listChars = 0UL;
    CONFIGRET cr = CR_FAILURE;

    for (uint32_t attempt = 0U; attempt < kCmListMaxRetries; ++attempt) {
        listChars = 0UL;
        cr = CM_Get_Device_Interface_List_SizeW(
            &listChars,
            &ifaceGuid,
            nullptr,
            CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (cr != CR_SUCCESS) {
            break;
        }
        if (listChars > kCmMaxListChars) {
            lastWin32Error_ = ERROR_INSUFFICIENT_BUFFER;
            StackBuf<128> capBuf;
            capBuf.PutStr("CM_Get_Device_Interface_List_SizeW exceeded safety cap (")
                  .PutU32(static_cast<uint32_t>(listChars))
                  .PutStr(" > ")
                  .PutU32(static_cast<uint32_t>(kCmMaxListChars))
                  .PutStr(" chars).");
            outError = capBuf.ToString();
            return false;
        }
        if (listChars <= 1UL) {
            ifaceList.Reset();
            cr = CR_SUCCESS;
            break;
        }

        if (!ifaceList.AllocZero(static_cast<size_t>(listChars) + 2U)) {
            cr = CR_OUT_OF_MEMORY;
            break;
        }
        cr = CM_Get_Device_Interface_ListW(
            &ifaceGuid,
            nullptr,
            ifaceList.Data(),
            listChars,
            CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (cr == CR_SUCCESS) {
            ifaceList.Data()[static_cast<size_t>(listChars)] = L'\0';
            ifaceList.Data()[static_cast<size_t>(listChars) + 1U] = L'\0';
            break;
        }
        if (cr != CR_BUFFER_SMALL) {
            break;
        }
    }

    if (cr != CR_SUCCESS) {
        lastWin32Error_ = CM_MapCrToWin32Err(cr, ERROR_GEN_FAILURE);
        StackBuf<96> crBuf;
        crBuf.PutStr("CM_Get_Device_Interface_ListW failed (CR=0x")
             .PutHex(static_cast<uint64_t>(cr), true)
             .PutStr("): ");
        outError = crBuf.ToString() + FormatWin32Error(lastWin32Error_);
        return false;
    }

    std::wstring wPath;
    if (ifaceList.Empty() ||
        !SelectMultiSzEntryW(ifaceList.Data(), static_cast<size_t>(listChars), deviceIndex, wPath)) {
        lastWin32Error_ = ERROR_NO_MORE_ITEMS;
        outError = DiagnoseMissingInterface(deviceIndex);
        return false;
    }

    HANDLE h = CreateFileW(
        wPath.c_str(),
        access,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        lastWin32Error_ = GetLastError();
        outError = "CreateFileW(" + WideToUtf8(wPath) + ") failed: " + FormatWin32Error(lastWin32Error_);
        if (IsDeviceDisconnectError(lastWin32Error_)) {
            outError += " [device disconnected or reset]";
        }
        return false;
    }

    handle_ = h;
    devicePath_ = WideToUtf8(wPath);
    return true;
}

void NuddcClient::Close() {
    if (handle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
    }
    devicePath_.clear();
}

bool NuddcClient::DeviceIoControlChecked(DWORD ioctlCode,
                                         const char* ioctlName,
                                         const void* inBuf,
                                         DWORD inSize,
                                         void* outBuf,
                                         DWORD outSize,
                                         std::string& outError) const {
    lastWin32Error_ = ERROR_SUCCESS;
    if (!IsOpen()) {
        lastWin32Error_ = ERROR_INVALID_HANDLE;
        outError = "Device handle is not open.";
        return false;
    }
    DWORD bytesReturned = 0;
    if (!DeviceIoControl(
            handle_,
            ioctlCode,
            const_cast<void*>(inBuf), inSize,
            outBuf, outSize,
            &bytesReturned,
            nullptr)) {
        lastWin32Error_ = GetLastError();
        outError = std::string(ioctlName) + " failed: " + FormatWin32Error(lastWin32Error_);
        if (IsDeviceDisconnectError(lastWin32Error_)) {
            outError += " [device disconnected or reset]";
        }
        return false;
    }
    if (outSize > 0U && bytesReturned != outSize) {
        StackBuf<128> buf;
        buf.PutStr(ioctlName)
           .PutStr(" returned unexpected size ")
           .PutU32(static_cast<uint32_t>(bytesReturned))
           .PutStr(" (expected ")
           .PutU32(static_cast<uint32_t>(outSize))
           .PutStr(").");
        outError = buf.ToString();
        return false;
    }
    return true;
}

bool NuddcClient::GetCaps(NUDDC_CAPS_OUT& outCaps, std::string& outError) const {
    NUDDC_CAPS_OUT caps{};
    if (!DeviceIoControlChecked(IOCTL_NUDDC_GET_CAPS, "IOCTL_NUDDC_GET_CAPS",
                                nullptr, 0U,
                                &caps, static_cast<DWORD>(sizeof(caps)),
                                outError)) {
        return false;
    }
    outCaps = caps;
    return true;
}

bool NuddcClient::GetStats(bool resetInterval, NUDDC_STATS_OUT& outStats, std::string& outError) const {
    NUDDC_STATS_IN in{};
    in.Flags = resetInterval ? NUDDC_STATS_FLAG_RESET : 0U;
    NUDDC_STATS_OUT stats{};
    if (!DeviceIoControlChecked(IOCTL_NUDDC_GET_STATS, "IOCTL_NUDDC_GET_STATS",
                                &in, static_cast<DWORD>(sizeof(in)),
                                &stats, static_cast<DWORD>(sizeof(stats)),
                                outError)) {
        return false;
    }
    outStats = stats;
    return true;
}

bool NuddcClient::SetTuningLive(const NUDDC_TUNING_PARAMS& requested,
                                NUDDC_TUNING_PARAMS& outEffective,
                                std::string& outError) const {
    NUDDC_TUNING_PARAMS inParams = requested;
    NUDDC_TUNING_PARAMS outParams{};
    if (!DeviceIoControlChecked(IOCTL_NUDDC_SET_TUNING_LIVE, "IOCTL_NUDDC_SET_TUNING_LIVE",
                                &inParams, static_cast<DWORD>(sizeof(inParams)),
                                &outParams, static_cast<DWORD>(sizeof(outParams)),
                                outError)) {
        return false;
    }
    outEffective = outParams;
    return true;
}

bool NuddcClient::SetTelemetryLease(bool enable, std::string& outError) const {
    NUDDC_TELEMETRY_LEASE_IN inReq{};
    inReq.Enable = enable ? 1U : 0U;
    return DeviceIoControlChecked(IOCTL_NUDDC_SET_TELEMETRY_LEASE, "IOCTL_NUDDC_SET_TELEMETRY_LEASE",
                                  &inReq, static_cast<DWORD>(sizeof(inReq)),
                                  nullptr, 0U,
                                  outError);
}

bool NuddcClient::GetAsioInfo(NUDDC_ASIO_INFO_OUT& outInfo, std::string& outError) const {
    NUDDC_ASIO_INFO_OUT info{};
    if (!DeviceIoControlChecked(IOCTL_NUDDC_GET_ASIO_INFO, "IOCTL_NUDDC_GET_ASIO_INFO",
                                nullptr, 0U,
                                &info, static_cast<DWORD>(sizeof(info)),
                                outError)) {
        return false;
    }
    outInfo = info;
    return true;
}

/* =========================================================================
 * Formatting Helpers
 * ========================================================================= */

const char* StreamStateToString(uint32_t state) {
    switch (state) {
        case NUDDC_STATE_CLOSED:    return "CLOSED";
        case NUDDC_STATE_OPENED:    return "OPENED";
        case NUDDC_STATE_READY:     return "READY";
        case NUDDC_STATE_RUNNING:   return "RUNNING";
        case NUDDC_STATE_STOPPING:  return "STOPPING";
        case NUDDC_STATE_ERROR:     return "ERROR";
        case NUDDC_STATE_SUSPENDED: return "SUSPENDED";
        default:                    return "UNKNOWN";
    }
}

const char* StreamOwnerToString(uint32_t owner) {
    switch (owner) {
        case NUDDC_OWNER_NONE:   return "NONE";
        case NUDDC_OWNER_ASIO:   return "ASIO";
        case NUDDC_OWNER_WASAPI: return "WASAPI";
        default:                 return "UNKNOWN";
    }
}

const char* FormatTagToString(uint32_t formatTag) {
    switch (formatTag) {
        case NUDDC_FMT_NONE:       return "NONE";
        case NUDDC_FMT_PCM_S32LE:  return "PCM_S32LE";
        case NUDDC_FMT_DSD_U32_BE: return "DSD_U32_BE";
        case NUDDC_FMT_DSD_U32_LE: return "DSD_U32_LE";
        default:                   return "UNKNOWN";
    }
}

const char* PacingModeToString(uint32_t mode) {
    switch (mode) {
        case NUDDC_PACING_DELTA_SIGMA_1ST: return "ds (DeltaSigma1st)";
        case NUDDC_PACING_SIMPLE_CHUNK:    return "simple (SimpleChunk)";
        case NUDDC_PACING_INFRA_BLK16:     return "blk16 (Infra-Pace Blk16)";
        default:                           return "unknown";
    }
}

const char* StartModeToString(uint32_t mode) {
    switch (mode) {
        case NUDDC_START_EXPLICIT_FRAME: return "explicit";
        case NUDDC_START_ASAP:           return "asap";
        default:                         return "unknown";
    }
}

const char* FbFilterModeToString(uint32_t mode) {
    switch (mode) {
        case NUDDC_FB_FILTER_LEGACY_1ST:  return "legacy (1st-order)";
        case NUDDC_FB_FILTER_ULTRAPURE_2: return "ultra-pure (Q16.48 Hampel+2nd)";
        default:                          return "unknown";
    }
}

const char* SimdModeToString(uint32_t mode) {
    switch (mode) {
        case NUDDC_SIMD_SSE2:      return "sse2";
        case NUDDC_SIMD_AVX2:      return "avx2";
        case NUDDC_SIMD_SSE2_NT:   return "sse2-nt";
        case NUDDC_SIMD_NOSIMD:    return "no-simd";
        case NUDDC_SIMD_NOSIMD_NT: return "no-simd-nt";
        default:                   return "unknown";
    }
}

const char* AsioBatchCodeToString(uint32_t batchCode) {
    switch (batchCode & 3U) {
        case NUDDC_ASIO_BATCH_1X: return "1x";
        case NUDDC_ASIO_BATCH_2X: return "2x";
        case NUDDC_ASIO_BATCH_4X: return "4x";
        case NUDDC_ASIO_BATCH_8X: return "8x";
        default:                  return "1x";
    }
}

uint32_t ResolvePreferredBufferFramesForRate(uint32_t prefFrames, uint32_t sampleRateHz) {
    if (prefFrames == NUDDC_PREF_BUF_HARMONIC) {
        if (sampleRateHz == 44100U) {
            return 3528U;
        }
        if (sampleRateHz == 88200U || sampleRateHz == 176400U ||
            sampleRateHz == 352800U || sampleRateHz == 705600U) {
            return 7056U;
        }
        return 3072U;
    }
    if (prefFrames == NUDDC_PREF_BUF_HARMONIC_LONG) {
        if (sampleRateHz == 44100U || sampleRateHz == 88200U || sampleRateHz == 176400U ||
            sampleRateHz == 352800U || sampleRateHz == 705600U) {
            return 7056U;
        }
        return 6144U;
    }
    if (prefFrames >= NUDDC_ASIO_MIN_BUFFER_FRAMES &&
        prefFrames <= NUDDC_ASIO_MAX_BUFFER_FRAMES &&
        (prefFrames % NUDDC_ASIO_BUFFER_GRANULARITY) == 0U) {
        return prefFrames;
    }
    if (sampleRateHz <= 48000U) {
        return 1024U;
    }
    if (sampleRateHz <= 96000U) {
        return 2048U;
    }
    return 4096U;
}

uint32_t ComputeCompactAsioRingCapForCtl(uint32_t sampleRateHz, uint32_t asioBufFrames, uint32_t batchMult) {
    const uint32_t effBatch       = (batchMult >= 2U) ? batchMult : 1U;
    const uint32_t liveBatch      = (effBatch < 8U) ? 8U : effBatch;
    const uint32_t maxUrbMs       = (sampleRateHz >= 705600U) ? 1U : (sampleRateHz >= 352800U) ? 8U : 16U;
    const uint32_t maxQ           = (sampleRateHz >= 352800U) ? 4U : 6U;
    const uint32_t maxFramesPerMs = (sampleRateHz + 999U) / 1000U;
    const uint32_t maxInFlight    = (maxUrbMs * maxFramesPerMs * maxQ) + 64U;
    const uint32_t batchBuf       = (liveBatch + 1U) * asioBufFrames;
    const uint32_t inflightPlus   = maxInFlight + (liveBatch * asioBufFrames);
    const uint32_t maxTargetFill  = (batchBuf > inflightPlus) ? batchBuf : inflightPlus;
    const uint32_t fourBuf        = 4U * asioBufFrames;
    const uint32_t twoTarget      = 2U * maxTargetFill;
    const uint32_t minNeeded      = (fourBuf > twoTarget) ? fourBuf : twoTarget;
    uint32_t       cap            = 16384U;

    while (cap < minNeeded && cap < NUDDC_RING_CAPACITY_FRAMES) {
        cap <<= 1;
    }
    if (cap > NUDDC_RING_CAPACITY_FRAMES) {
        cap = NUDDC_RING_CAPACITY_FRAMES;
    }
    return cap;
}

uint32_t ComputeEffectiveAsioBatchMultiplier(uint32_t asioBufferFrames,
                                             uint32_t activeUrbMs,
                                             uint32_t sampleRateHz,
                                             uint32_t ringCapacityFrames,
                                             uint32_t activeQueueCount,
                                             uint32_t requestedBatch) {
    uint32_t reqBatch = 1U;
    if (requestedBatch >= 8U) {
        reqBatch = 8U;
    } else if (requestedBatch >= 4U) {
        reqBatch = 4U;
    } else if (requestedBatch >= 2U) {
        reqBatch = 2U;
    }
    if (ringCapacityFrames == 0U || asioBufferFrames == 0U || reqBatch <= 1U) {
        return 1U;
    }

    uint32_t effQ = (activeQueueCount == 0U) ? 3U : activeQueueCount;
    if (effQ < NUDDC_MIN_QUEUE_COUNT) {
        effQ = NUDDC_MIN_QUEUE_COUNT;
    } else if (effQ > NUDDC_MAX_QUEUE_COUNT) {
        effQ = NUDDC_MAX_QUEUE_COUNT;
    }
    const uint64_t urbFrames64 =
        (static_cast<uint64_t>(activeUrbMs) * static_cast<uint64_t>(sampleRateHz) + 999ULL) / 1000ULL + 8ULL;
    const uint64_t inFlightFrames64 =
        (static_cast<uint64_t>(activeUrbMs) *
         static_cast<uint64_t>(effQ) *
         static_cast<uint64_t>(sampleRateHz) + 999ULL) / 1000ULL + 16ULL;
    const uint64_t usbFloor64 = (inFlightFrames64 > urbFrames64 * 2ULL) ? inFlightFrames64 : (urbFrames64 * 2ULL);

    const uint32_t halfCap = (ringCapacityFrames / 2U) & ~7U;
    const uint32_t capMinusBuf =
        (ringCapacityFrames > asioBufferFrames)
            ? ((ringCapacityFrames - asioBufferFrames) & ~7U)
            : (ringCapacityFrames & ~7U);
    const uint32_t maxSafeFill =
        (halfCap > 0U && halfCap < capMinusBuf) ? halfCap : capMinusBuf;
    if (maxSafeFill == 0U) {
        return 1U;
    }

    const uint64_t buf64     = static_cast<uint64_t>(asioBufferFrames);
    const uint64_t baseLow64 = (buf64 > usbFloor64) ? buf64 : usbFloor64;
    for (uint32_t m = reqBatch; m > 1U; m >>= 1) {
        if (baseLow64 + buf64 * static_cast<uint64_t>(m) <= static_cast<uint64_t>(maxSafeFill)) {
            return m;
        }
    }
    return 1U;
}

void FormatAsioBatchSummaryTo(StrBuf& out,
                              const NUDDC_TUNING_PARAMS& tuning,
                              uint32_t sampleRateHz,
                              bool hasPrefBuf,
                              uint32_t prefBufFrames) noexcept {
    uint32_t bufFrames = 0U;
    uint32_t ringCap   = 0U;
    if (sampleRateHz > 0U) {
        const uint32_t reqMult = NUDDC_ASIO_BATCH_CODE_TO_MULT(NUDDC_EXT_GET_BATCH_CODE(tuning.ExtFlags));
        bufFrames = ResolvePreferredBufferFramesForRate(
            hasPrefBuf ? prefBufFrames : NUDDC_PREF_BUF_AUTO, sampleRateHz);
        const bool compactRing =
            (tuning.ZeroCopyMode != 0U) &&
            ((tuning.ExtFlags & NUDDC_EXT_REQ_CHAINED_MDL) != 0U) &&
            ((tuning.ExtFlags & NUDDC_EXT_STAT_CHAINED_MDL_FALLBACK) == 0U);
        ringCap = compactRing
            ? ComputeCompactAsioRingCapForCtl(sampleRateHz, bufFrames, reqMult)
            : NUDDC_RING_CAPACITY_FRAMES;
    }
    FormatAsioBatchSummaryCoreTo(out, tuning, sampleRateHz, bufFrames, ringCap, "ring headroom snap");
}

std::string FormatAsioBatchSummary(const NUDDC_TUNING_PARAMS& tuning,
                                   uint32_t sampleRateHz,
                                   bool hasPrefBuf,
                                   uint32_t prefBufFrames) {
    StackBuf<128> sb;
    FormatAsioBatchSummaryTo(sb, tuning, sampleRateHz, hasPrefBuf, prefBufFrames);
    return sb.ToString();
}

void FormatAsioBatchSummaryLiveTo(StrBuf& out,
                                  const NUDDC_TUNING_PARAMS& tuning,
                                  uint32_t sampleRateHz,
                                  uint32_t activeBufFrames,
                                  uint32_t activeRingCap) noexcept {
    FormatAsioBatchSummaryCoreTo(out, tuning, sampleRateHz, activeBufFrames, activeRingCap, "live ring headroom");
}

std::string FormatAsioBatchSummaryLive(const NUDDC_TUNING_PARAMS& tuning,
                                       uint32_t sampleRateHz,
                                       uint32_t activeBufFrames,
                                       uint32_t activeRingCap) {
    StackBuf<128> sb;
    FormatAsioBatchSummaryLiveTo(sb, tuning, sampleRateHz, activeBufFrames, activeRingCap);
    return sb.ToString();
}

bool IsValidPreferredBufferFrames(uint32_t frames) {
    if (frames == NUDDC_PREF_BUF_AUTO ||
        frames == NUDDC_PREF_BUF_HARMONIC ||
        frames == NUDDC_PREF_BUF_HARMONIC_LONG) {
        return true;
    }
    return frames >= NUDDC_ASIO_MIN_BUFFER_FRAMES &&
           frames <= NUDDC_ASIO_MAX_BUFFER_FRAMES &&
           (frames % NUDDC_ASIO_BUFFER_GRANULARITY) == 0U;
}

bool ParseBufferFramesArg(const char* val, uint32_t& outFrames, std::string& outError) {
    outError.clear();
    if (val == nullptr || val[0] == '\0') {
        outError = "--frames must be 'auto', 'harmonic', 'harmonic-long', or a multiple of 8 in 64..8192.";
        return false;
    }
    if (EqI(val, "auto") || std::strcmp(val, "0") == 0) {
        outFrames = NUDDC_PREF_BUF_AUTO;
        return true;
    }
    if (EqI(val, "harmonic") || std::strcmp(val, "1") == 0) {
        outFrames = NUDDC_PREF_BUF_HARMONIC;
        return true;
    }
    if (EqI(val, "harmonic-long") || EqI(val, "harmonic_long") || std::strcmp(val, "2") == 0) {
        outFrames = NUDDC_PREF_BUF_HARMONIC_LONG;
        return true;
    }
    uint32_t parsed = 0U;
    if (!ParseUint32Strict(val, parsed) || !IsValidPreferredBufferFrames(parsed)) {
        outError = "--frames must be 'auto', 'harmonic', 'harmonic-long', or a multiple of 8 in 64..8192.";
        return false;
    }
    outFrames = parsed;
    return true;
}

void FormatBufferSettingTo(StrBuf& out, bool exists, uint32_t frames) noexcept {
    if (!exists || frames == NUDDC_PREF_BUF_AUTO) {
        out.PutStr("auto (1024 / 2048 / 4096)");
        return;
    }
    if (frames == NUDDC_PREF_BUF_HARMONIC) {
        out.PutStr("harmonic (3528 / 3072 / 7056)");
        return;
    }
    if (frames == NUDDC_PREF_BUF_HARMONIC_LONG) {
        out.PutStr("harmonic-long (7056 / 6144)");
        return;
    }
    out.PutU32(frames).PutStr(" frames (fixed override)");
    if (!IsValidPreferredBufferFrames(frames)) {
        out.PutStr(" [WARN: out of range or not a multiple of 8]");
    }
}

std::string FormatBufferSetting(bool exists, uint32_t frames) {
    StackBuf<128> sb;
    FormatBufferSettingTo(sb, exists, frames);
    return sb.ToString();
}

const char* TelemetryModeToString(uint32_t mode) {
    switch (mode) {
        case NUDDC_TELEM_SILENT: return "0 (Silent)";
        case NUDDC_TELEM_FULL:   return "1 (Full)";
        default:                 return "unknown";
    }
}

void FormatClampedFlagsTo(StrBuf& out, uint32_t flags) noexcept {
    if (flags == 0U) {
        out.PutStr("none");
        return;
    }
    static constexpr struct {
        uint32_t    bit;
        const char* name;
    } kFlags[] = {
        { NUDDC_CLAMP_URB_MS,         "UrbMs" },
        { NUDDC_CLAMP_QUEUE_COUNT,    "QueueCount" },
        { NUDDC_CLAMP_IIR_SHIFT_K,    "IirShiftK" },
        { NUDDC_CLAMP_CAPTURE_FRAMES, "CaptureFrames" },
        { NUDDC_CLAMP_START_MARGIN,   "StartMargin" },
        { NUDDC_CLAMP_EP0_POLL_MS,    "Ep0PollMs" },
        { NUDDC_CLAMP_FB_URB_MS,      "FbUrbMs" },
        { NUDDC_CLAMP_WAVERT_BUFFER,  "WaveRtBuffer" },
        { NUDDC_CLAMP_PREROLL_MS,     "PrerollMs" },
        { NUDDC_CLAMP_PACING_MODE,    "PACING" },
        { NUDDC_CLAMP_ZERO_COPY,      "ZERO_COPY" }
    };
    bool first = true;
    uint32_t knownMask = 0U;
    for (const auto& f : kFlags) {
        knownMask |= f.bit;
        if ((flags & f.bit) != 0U) {
            if (!first) { out.PutChar('|'); }
            out.PutStr(f.name);
            first = false;
        }
    }
    if ((flags & ~knownMask) != 0U) {
        if (!first) { out.PutChar('|'); }
        out.PutStr("0x").PutHex(static_cast<uint64_t>(flags & ~knownMask), false);
    }
}

std::string ClampedFlagsToString(uint32_t flags) {
    StackBuf<160> sb;
    FormatClampedFlagsTo(sb, flags);
    return sb.ToString();
}

void FormatContiguousDmaFlagsTo(StrBuf& out, uint32_t flags) noexcept {
    if (flags == 0U) {
        out.PutStr("none (NonPagedPool fallback)");
        return;
    }
    static constexpr struct {
        uint32_t    bit;
        const char* name;
    } kFlags[] = {
        { NUDDC_DMA_FLAG_SHM_CONTIGUOUS,      "ShmContig" },
        { NUDDC_DMA_FLAG_OUT_CONTIGUOUS,      "OutDmaBufContig" },
        { NUDDC_DMA_FLAG_WASAPI_CONTIGUOUS,   "WasapiBufContig" },
        { NUDDC_DMA_FLAG_SHM_BELOW_4GB,       "Shm<4GB" },
        { NUDDC_DMA_FLAG_OUT_BELOW_4GB,       "Out<4GB" },
        { NUDDC_DMA_FLAG_WASAPI_BELOW_4GB,    "Wasapi<4GB" },
        { NUDDC_DMA_FLAG_FB_BELOW_4GB,        "Fb<4GB" },
        { NUDDC_DMA_FLAG_WASAPI_NO_64K_SPLIT, "WasapiNo64kSplit" }
    };
    bool first = true;
    uint32_t knownMask = 0U;
    for (const auto& f : kFlags) {
        knownMask |= f.bit;
        if ((flags & f.bit) != 0U) {
            if (!first) { out.PutChar('|'); }
            out.PutStr(f.name);
            first = false;
        }
    }
    if ((flags & ~knownMask) != 0U) {
        if (!first) { out.PutChar('|'); }
        out.PutStr("0x").PutHex(static_cast<uint64_t>(flags & ~knownMask), false);
    }
}

std::string ContiguousDmaFlagsToString(uint32_t flags) {
    StackBuf<192> sb;
    FormatContiguousDmaFlagsTo(sb, flags);
    return sb.ToString();
}

void FormatExtFlagsTo(StrBuf& out, uint16_t extFlags) noexcept {
    const char* fbSparseStr = "OFF";
    if ((extFlags & NUDDC_EXT_STAT_FB_SPARSE_FALLBACK) != 0U) {
        fbSparseStr = "FALLBACK";
    } else if ((extFlags & NUDDC_EXT_STAT_FB_SPARSE_ACTIVE) != 0U) {
        fbSparseStr = ((extFlags & NUDDC_EXT_REQ_FB_SPARSE_1PKT) != 0U) ? "ON" : "ACTIVE";
    } else if ((extFlags & NUDDC_EXT_REQ_FB_SPARSE_1PKT) != 0U) {
        fbSparseStr = "ON(req)";
    }

    const char* chainedMdlStr = "OFF";
    if ((extFlags & NUDDC_EXT_STAT_CHAINED_MDL_FALLBACK) != 0U) {
        chainedMdlStr = "FALLBACK";
    } else if ((extFlags & NUDDC_EXT_STAT_CHAINED_MDL_ACTIVE) != 0U) {
        chainedMdlStr = ((extFlags & NUDDC_EXT_REQ_CHAINED_MDL) != 0U) ? "ON" : "ACTIVE";
    } else if ((extFlags & NUDDC_EXT_REQ_CHAINED_MDL) != 0U) {
        chainedMdlStr = "ON(req)";
    }

    const char* ppmCacheStr = "OFF";
    if ((extFlags & NUDDC_EXT_REQ_PPM_CACHE) != 0U) {
        ppmCacheStr = ((extFlags & NUDDC_EXT_STAT_PPM_CACHE_HIT) != 0U) ? "HIT" : "ON";
    }

    out.PutStr("FbSparse=").PutStr(fbSparseStr)
       .PutStr(", ChainedMdl=").PutStr(chainedMdlStr)
       .PutStr(", PpmCache=").PutStr(ppmCacheStr);

    const uint32_t batchCode = NUDDC_EXT_GET_BATCH_CODE(extFlags);
    if (batchCode != NUDDC_ASIO_BATCH_1X) {
        out.PutStr(", Batch=").PutStr(AsioBatchCodeToString(batchCode));
    }
    if ((extFlags & NUDDC_EXT_STAT_CRYSTAL_LOCKED) != 0U) {
        out.PutStr(", CrystalLock=LOCKED");
    }
    if ((extFlags & NUDDC_EXT_STAT_TYPE2_ACTIVE) != 0U) {
        out.PutStr(", Type2=ON");
    }
    if ((extFlags & NUDDC_EXT_STAT_TELEM_LEASE_ACTIVE) != 0U) {
        out.PutStr(", TelemLease=ON");
    }
}

std::string ExtFlagsToString(uint16_t extFlags) {
    StackBuf<192> sb;
    FormatExtFlagsTo(sb, extFlags);
    return sb.ToString();
}

bool ParseStatsArgs(int argc,
                    const char* const* argv,
                    bool& outWatch,
                    uint32_t& outWatchMs,
                    bool& outReset,
                    std::string& outError) {
    outWatch = false;
    outWatchMs = 1000U;
    outReset = false;
    outError.clear();

    if (argc < 0 || (argc > 0 && argv == nullptr)) {
        outError = "Invalid stats argument array.";
        return false;
    }

    bool watch = false;
    uint32_t watchMs = 1000U;
    bool reset = false;

    for (int i = 0; i < argc; ++i) {
        const char* arg = argv[i];
        if (arg == nullptr) {
            outError = "Null stats argument.";
            return false;
        }
        if (std::strcmp(arg, "--watch") == 0) {
            watch = true;
            if (i + 1 < argc) {
                const char* next = argv[i + 1];
                if (next == nullptr) {
                    outError = "Null stats argument.";
                    return false;
                }
                if (!(next[0] == '-' && next[1] == '-')) {
                    uint32_t parsedMs = 0U;
                    if (!ParseUint32Strict(next, parsedMs) || parsedMs < 50U || parsedMs > 60000U) {
                        outError = "--watch interval must be 50..60000 ms.";
                        return false;
                    }
                    watchMs = parsedMs;
                    ++i;
                }
            }
        } else if (std::strcmp(arg, "--reset") == 0) {
            reset = true;
        } else {
            outError = std::string("Unknown stats option: ") + arg;
            return false;
        }
    }

    outWatch = watch;
    outWatchMs = watchMs;
    outReset = reset;
    return true;
}

bool ParseTuneArgs(int argc,
                   const char* const* argv,
                   NUDDC_TUNING_PARAMS& inOutParams,
                   bool& outModified,
                   bool& outTouchedAsioOnly,
                   std::string& outError) {
    outModified = false;
    outTouchedAsioOnly = false;
    outError.clear();

    if (argc < 0 || (argc > 0 && argv == nullptr)) {
        outError = "Invalid tune argument array.";
        return false;
    }

    NUDDC_TUNING_PARAMS working = inOutParams;
    working.ExtFlags = static_cast<uint16_t>(
        (working.ExtFlags & NUDDC_EXT_REQ_MASK) &
        static_cast<uint16_t>(~NUDDC_EXT_REQ_PREROLL_EXPLICIT));
    bool modified = false;
    bool touchedAsioOnly = false;

    static_assert(NUDDC_TELEM_SILENT == 0U && NUDDC_TELEM_FULL == 1U,
                  "TelemetryMode toggle assumes SILENT=0, FULL=1");
    static_assert(sizeof(working.ZeroCopyMode) == sizeof(uint32_t) &&
                  sizeof(working.FbPhaseAlign) == sizeof(uint32_t) &&
                  sizeof(working.TelemetryMode) == sizeof(uint32_t),
                  "BoolTuneOpt fieldOffset assumes 32-bit unsigned fields");
    struct BoolTuneOpt {
        const char* opt;
        const char* extraZero;
        const char* extraOne;
        uint16_t    extBit;
        uint16_t    fieldOffset;
    };
    static constexpr BoolTuneOpt kBoolOpts[] = {
        { "--zerocopy",    "copy",       "zerocopy", 0U,                           static_cast<uint16_t>(offsetof(NUDDC_TUNING_PARAMS, ZeroCopyMode)) },
        { "--fb-align",    "asap",       "explicit", 0U,                           static_cast<uint16_t>(offsetof(NUDDC_TUNING_PARAMS, FbPhaseAlign)) },
        { "--fb-sparse",   "contiguous", "sparse",   NUDDC_EXT_REQ_FB_SPARSE_1PKT, 0U },
        { "--chained-mdl", nullptr,      nullptr,    NUDDC_EXT_REQ_CHAINED_MDL,    0U },
        { "--ppm-cache",   nullptr,      nullptr,    NUDDC_EXT_REQ_PPM_CACHE,      0U },
        { "--telem",       "silent",     "full",     0U,                           static_cast<uint16_t>(offsetof(NUDDC_TUNING_PARAMS, TelemetryMode)) },
    };

    for (int i = 0; i < argc; ++i) {
        const char* opt = argv[i];
        if (opt == nullptr) {
            outError = "Null tune argument.";
            return false;
        }
        auto needVal = [&](const char*& val) -> bool {
            if (i + 1 >= argc || argv[i + 1] == nullptr) {
                outError = std::string("Missing value for ") + opt;
                return false;
            }
            val = argv[++i];
            return true;
        };

        const char* val = nullptr;
        uint32_t num = 0U;

        bool matchedBool = false;
        for (const auto& b : kBoolOpts) {
            if (std::strcmp(opt, b.opt) == 0) {
                if (!needVal(val)) return false;
                if (!ParseToggleVal(val, b.extraZero, b.extraOne, num)) {
                    StackBuf<64> msg;
                    msg.PutStr(b.opt).PutStr(" must be 0 or 1.");
                    outError = msg.ToString();
                    return false;
                }
                if (b.extBit != 0U) {
                    working.ExtFlags = (num != 0U)
                        ? static_cast<uint16_t>(working.ExtFlags | b.extBit)
                        : static_cast<uint16_t>(working.ExtFlags & ~b.extBit);
                } else {
                    std::memcpy(reinterpret_cast<char*>(&working) + b.fieldOffset, &num, sizeof(num));
                }
                matchedBool = true;
                break;
            }
        }
        if (matchedBool) {
            modified = true;
            continue;
        }

        if (std::strcmp(opt, "--urb") == 0) {
            if (!needVal(val)) return false;
            if (!ParseUint32Strict(val, num) ||
                (num != 1U && num != 2U && num != 4U && num != 8U && num != 16U)) {
                outError = "--urb must be 1, 2, 4, 8, or 16.";
                return false;
            }
            working.UrbMs = num;
            modified = true;
        } else if (std::strcmp(opt, "--queue") == 0) {
            if (!needVal(val)) return false;
            if (!ParseUint32Strict(val, num) ||
                num < NUDDC_MIN_QUEUE_COUNT || num > NUDDC_MAX_QUEUE_COUNT) {
                outError = "--queue must be 2..6.";
                return false;
            }
            working.UrbQueueCount = num;
            modified = true;
        } else if (std::strcmp(opt, "--fb-urb") == 0) {
            if (!needVal(val)) return false;
            if (EqI(val, "auto") || std::strcmp(val, "0") == 0) {
                working.FbUrbMs = NUDDC_FB_URB_MS_AUTO;
            } else if (ParseUint32Strict(val, num) && (num == 4U || num == 8U || num == 16U)) {
                working.FbUrbMs = num;
            } else {
                outError = "--fb-urb must be 0 (auto), 4, 8, or 16.";
                return false;
            }
            modified = true;
        } else if (std::strcmp(opt, "--fb-filter") == 0) {
            if (!needVal(val)) return false;
            if (EqI(val, "legacy") || std::strcmp(val, "0") == 0 || EqI(val, "1st")) {
                working.FeedbackFilterMode = NUDDC_FB_FILTER_LEGACY_1ST;
            } else if (EqI(val, "ultra-pure") || EqI(val, "ultrapure") ||
                       std::strcmp(val, "1") == 0 || EqI(val, "2nd")) {
                working.FeedbackFilterMode = NUDDC_FB_FILTER_ULTRAPURE_2;
            } else {
                outError = "--fb-filter must be 'legacy' or 'ultra-pure'.";
                return false;
            }
            modified = true;
        } else if (std::strcmp(opt, "--preroll") == 0) {
            if (!needVal(val)) return false;
            if (EqI(val, "off")) {
                num = 0U;
            } else if (!ParseUint32Strict(val, num) || num > NUDDC_MAX_PREROLL_MS) {
                StackBuf<64> msg;
                msg.PutStr("--preroll must be 0..").PutU32(NUDDC_MAX_PREROLL_MS).PutStr(" (ms).");
                outError = msg.ToString();
                return false;
            }
            working.RateChangePrerollMs = static_cast<uint16_t>(num);
            working.ExtFlags = static_cast<uint16_t>(working.ExtFlags | NUDDC_EXT_REQ_PREROLL_EXPLICIT);
            modified = true;
        } else if (std::strcmp(opt, "--pacing") == 0) {
            if (!needVal(val)) return false;
            if (EqI(val, "ds") || EqI(val, "delta-sigma") || std::strcmp(val, "0") == 0) {
                working.PacingMode = NUDDC_PACING_DELTA_SIGMA_1ST;
            } else if (EqI(val, "simple") || std::strcmp(val, "1") == 0) {
                working.PacingMode = NUDDC_PACING_SIMPLE_CHUNK;
            } else if (EqI(val, "blk16") || EqI(val, "infra-blk16") ||
                       EqI(val, "infra_blk16") || std::strcmp(val, "2") == 0) {
                working.PacingMode = NUDDC_PACING_INFRA_BLK16;
            } else {
                outError = "--pacing must be 'ds', 'simple', or 'blk16'.";
                return false;
            }
            modified = true;
        } else if (std::strcmp(opt, "--capture") == 0) {
            if (!needVal(val)) return false;
            if (!ParseUint32Strict(val, num) ||
                num < NUDDC_MIN_CAPTURE_FRAMES || num > NUDDC_MAX_CAPTURE_FRAMES) {
                outError = "--capture must be 1..16.";
                return false;
            }
            working.FeedbackCaptureFrames = num;
            modified = true;
        } else if (std::strcmp(opt, "--k") == 0) {
            if (!needVal(val)) return false;
            if (!ParseUint32Strict(val, num) || num > NUDDC_MAX_IIR_SHIFT_K) {
                StackBuf<64> msg;
                msg.PutStr("--k must be 0..").PutU32(NUDDC_MAX_IIR_SHIFT_K).PutChar('.');
                outError = msg.ToString();
                return false;
            }
            working.FeedbackIirShiftK = num;
            modified = true;
        } else if (std::strcmp(opt, "--start") == 0) {
            if (!needVal(val)) return false;
            if (EqI(val, "explicit") || std::strcmp(val, "0") == 0) {
                working.StartMode = NUDDC_START_EXPLICIT_FRAME;
            } else if (EqI(val, "asap") || std::strcmp(val, "1") == 0) {
                working.StartMode = NUDDC_START_ASAP;
            } else {
                outError = "--start must be 'explicit' or 'asap'.";
                return false;
            }
            modified = true;
        } else if (std::strcmp(opt, "--margin") == 0) {
            if (!needVal(val)) return false;
            if (!ParseUint32Strict(val, num) ||
                num < NUDDC_MIN_START_MARGIN || num > NUDDC_MAX_START_MARGIN) {
                outError = "--margin must be 2..16.";
                return false;
            }
            working.StartMarginFrames = num;
            modified = true;
        } else if (std::strcmp(opt, "--ep0-poll") == 0) {
            if (!needVal(val)) return false;
            if (!ParseUint32Strict(val, num) || num != 0U) {
                outError = "--ep0-poll has been removed (EP0 is always silent: 0).";
                return false;
            }
            working.DebugEp0PollMs = 0U;
            modified = true;
        } else if (std::strcmp(opt, "--asio-cpu") == 0) {
            if (!needVal(val)) return false;
            const uint32_t maxCpu = GetMaxAsioCpuIndex();
            if (EqI(val, "default") || EqI(val, "auto")) {
                working.TargetAsioCpuIndex = NUDDC_CPU_UNCHANGED;
            } else if (EqI(val, "keep") || EqI(val, "unchanged")) {
                /* Preserve current TargetAsioCpuIndex without altering pin/auto state */
            } else if (ParseUint32Strict(val, num) && num <= maxCpu) {
                working.TargetAsioCpuIndex = num;
            } else {
                StackBuf<96> msg;
                msg.PutStr("--asio-cpu must be 0..").PutU32(maxCpu).PutStr(", 'auto', 'default', or 'keep'.");
                outError = msg.ToString();
                return false;
            }
            modified = true;
            touchedAsioOnly = true;
        } else if (std::strcmp(opt, "--simd") == 0) {
            if (!needVal(val)) return false;
            if (EqI(val, "sse2") || std::strcmp(val, "0") == 0) {
                working.AsioSimdMode = NUDDC_SIMD_SSE2;
            } else if (EqI(val, "avx2") || std::strcmp(val, "1") == 0) {
                working.AsioSimdMode = NUDDC_SIMD_AVX2;
            } else if (EqI(val, "sse2-nt") || EqI(val, "sse2_nt") ||
                       EqI(val, "sse2nt") || std::strcmp(val, "2") == 0) {
                working.AsioSimdMode = NUDDC_SIMD_SSE2_NT;
            } else if (EqI(val, "no-simd") || EqI(val, "no_simd") ||
                       EqI(val, "nosimd") || EqI(val, "0-simd") ||
                       EqI(val, "scalar") || std::strcmp(val, "3") == 0) {
                working.AsioSimdMode = NUDDC_SIMD_NOSIMD;
            } else if (EqI(val, "no-simd-nt") || EqI(val, "nosimd-nt") ||
                       EqI(val, "no_simd_nt") || EqI(val, "0-simd-nt") ||
                       EqI(val, "movnti") || std::strcmp(val, "4") == 0) {
                working.AsioSimdMode = NUDDC_SIMD_NOSIMD_NT;
            } else {
                outError = "--simd must be 'sse2', 'avx2', 'sse2-nt', 'no-simd', or 'no-simd-nt'.";
                return false;
            }
            modified = true;
            touchedAsioOnly = true;
        } else if (std::strcmp(opt, "--batch") == 0) {
            if (!needVal(val)) return false;
            uint32_t batchCode = NUDDC_ASIO_BATCH_1X;
            if (EqI(val, "1") || EqI(val, "1x")) {
                batchCode = NUDDC_ASIO_BATCH_1X;
            } else if (EqI(val, "2") || EqI(val, "2x")) {
                batchCode = NUDDC_ASIO_BATCH_2X;
            } else if (EqI(val, "4") || EqI(val, "4x")) {
                batchCode = NUDDC_ASIO_BATCH_4X;
            } else if (EqI(val, "8") || EqI(val, "8x")) {
                batchCode = NUDDC_ASIO_BATCH_8X;
            } else {
                outError = "--batch must be 1, 2, 4, or 8 (or 1x, 2x, 4x, 8x).";
                return false;
            }
            working.ExtFlags = NUDDC_EXT_SET_BATCH_CODE(working.ExtFlags, batchCode);
            modified = true;
            touchedAsioOnly = true;
        } else {
            outError = std::string("Unknown tune option: ") + opt;
            return false;
        }
    }

    inOutParams = working;
    outModified = modified;
    outTouchedAsioOnly = touchedAsioOnly;
    return true;
}

void FormatSupportedRatesTo(StrBuf& out, uint32_t mask) noexcept {
    static constexpr struct {
        uint32_t    bit;
        const char* label;
    } kRates[] = {
        {0, "44.1k"}, {1, "48k"},   {2, "88.2k"},  {3, "96k"},
        {4, "176.4k"}, {5, "192k"}, {6, "352.8k"}, {7, "384k"},
        {8, "705.6k"}, {9, "768k"}
    };
    bool first = true;
    for (const auto& r : kRates) {
        if ((mask & (1U << r.bit)) != 0U) {
            if (!first) { out.PutStr(", "); }
            out.PutStr(r.label);
            first = false;
        }
    }
    if (first) {
        out.PutStr("(none)");
    }
}

std::string SupportedRatesToString(uint32_t mask) {
    StackBuf<128> sb;
    FormatSupportedRatesTo(sb, mask);
    return sb.ToString();
}

double Fixed16_16ToDouble(uint32_t val) {
    return static_cast<double>(val) / 65536.0;
}

double Fixed32_32ToDouble(uint64_t val) {
    return static_cast<double>(val) / 4294967296.0;
}

double PpmFromNominal(double samplesPerUframe, uint32_t sampleRateHz) noexcept {
    if (sampleRateHz == 0U || samplesPerUframe <= 0.0) {
        return 0.0;
    }
    const double nominal = static_cast<double>(sampleRateHz) / 8000.0;
    return ((samplesPerUframe - nominal) / nominal) * 1.0e6;
}

void FormatPpmTagTo(StrBuf& out, double samplesPerUframe, uint32_t sampleRateHz) noexcept {
    if (sampleRateHz == 0U || samplesPerUframe <= 0.0) {
        out.PutStr("(N/A)");
        return;
    }
    out.PutChar('(').PutFixed(PpmFromNominal(samplesPerUframe, sampleRateHz), 1U).PutStr(" ppm)");
}

std::string FormatPpmTag(double samplesPerUframe, uint32_t sampleRateHz) {
    StackBuf<32> sb;
    FormatPpmTagTo(sb, samplesPerUframe, sampleRateHz);
    return sb.ToString();
}

void FormatUsageDynamicBlockTo(StrBuf& out) noexcept {
    out.PutU32(NUDDC_MAX_PREROLL_MS)
       .PutStr("              Rate-change-only digital-zero pre-roll (ms)\n"
               "        --pacing ds|simple|blk16      Packet length pacing algorithm\n"
               "        --capture 1..16               Feedback capture window (valid packets)\n"
               "        --k 0..")
       .PutU32(NUDDC_MAX_IIR_SHIFT_K)
       .PutStr("                      Feedback IIR shift k (2^-k)\n");
}

/* =========================================================================
 * Presets
 * ========================================================================= */

bool ParseTuningPreset(const std::string& text, TuningPreset& outPreset) {
    const char* s = text.c_str();
    if (EqI(s, "ultra-quiet") || EqI(s, "ultraquiet")) {
        outPreset = TuningPreset::UltraQuiet;
        return true;
    }
    if (EqI(s, "balanced")) {
        outPreset = TuningPreset::Balanced;
        return true;
    }
    if (EqI(s, "low-latency") || EqI(s, "lowlatency")) {
        outPreset = TuningPreset::LowLatency;
        return true;
    }
    if (EqI(s, "compat") || EqI(s, "reference")) {
        outPreset = TuningPreset::Compat;
        return true;
    }
    return false;
}

bool ParsePresetArgs(int argc,
                     const char* const* argv,
                     TuningPreset& outPreset,
                     bool& outSaveBuffer,
                     bool& outKeepTelemetry,
                     std::string& outError) {
    outPreset = TuningPreset::UltraQuiet;
    outSaveBuffer = false;
    outKeepTelemetry = false;
    outError.clear();

    bool hasPreset = false;
    for (int i = 0; i < argc; ++i) {
        const char* arg = (argv != nullptr) ? argv[i] : nullptr;
        if (arg == nullptr) {
            outError = "Null preset argument.";
            return false;
        }
        if (std::strcmp(arg, "--save-buffer") == 0) {
            outSaveBuffer = true;
        } else if (std::strcmp(arg, "--keep-telemetry") == 0) {
            outKeepTelemetry = true;
        } else if (arg[0] == '-' && arg[1] == '-') {
            outError = std::string("Unknown preset option: ") + arg;
            return false;
        } else if (!hasPreset) {
            if (!ParseTuningPreset(arg, outPreset)) {
                outError = std::string("Unknown preset '") + arg +
                           "'. Expected: ultra-quiet|balanced|low-latency|compat.";
                return false;
            }
            hasPreset = true;
        } else {
            outError = std::string("Unexpected extra argument: ") + arg;
            return false;
        }
    }

    if (!hasPreset) {
        outError = "Usage: nuddc-ctl preset <ultra-quiet|balanced|low-latency|compat> [--save-buffer] [--keep-telemetry]";
        return false;
    }
    return true;
}

const char* TuningPresetToString(TuningPreset preset) {
    switch (preset) {
        case TuningPreset::UltraQuiet: return "ultra-quiet";
        case TuningPreset::Balanced:   return "balanced";
        case TuningPreset::LowLatency: return "low-latency";
        case TuningPreset::Compat:     return "compat";
    }
    return "unknown";
}

void BuildPresetTuning(TuningPreset preset, uint32_t sampleRateHz, NUDDC_TUNING_PARAMS& outParams) {
    (void)sampleRateHz;
    outParams = NUDDC_TUNING_PARAMS{};

    switch (preset) {
        case TuningPreset::UltraQuiet:
            /* Always request 16ms / k=6 so PersistedTuningV1 stays intact; kernel clamps Effective* on >=352.8kHz. */
            outParams.UrbMs                 = 16U;
            outParams.UrbQueueCount         = 3U;
            outParams.PacingMode            = NUDDC_PACING_DELTA_SIGMA_1ST;
            outParams.FeedbackCaptureFrames = NUDDC_DEFAULT_CAPTURE_FRAMES;
            outParams.FeedbackIirShiftK     = 6U;
            outParams.StartMode             = NUDDC_START_EXPLICIT_FRAME;
            outParams.StartMarginFrames     = 6U;
            outParams.DebugEp0PollMs        = 0U;
            outParams.TargetAsioCpuIndex    = NUDDC_DEFAULT_ASIO_CPU;
            outParams.ZeroCopyMode          = 1U;
            outParams.FbUrbMs               = NUDDC_FB_URB_MS_AUTO;
            outParams.FbPhaseAlign          = 1U;
            outParams.FeedbackFilterMode    = NUDDC_FB_FILTER_ULTRAPURE_2;
            outParams.AsioSimdMode          = NUDDC_SIMD_SSE2_NT;
            outParams.TelemetryMode         = NUDDC_TELEM_SILENT;
            outParams.RateChangePrerollMs   = static_cast<uint16_t>(NUDDC_DEFAULT_PREROLL_MS);
            outParams.ExtFlags              = static_cast<uint16_t>(NUDDC_EXT_REQ_DEFAULT_MASK);
            break;

        case TuningPreset::Balanced:
            outParams.UrbMs                 = 4U;
            outParams.UrbQueueCount         = 3U;
            outParams.PacingMode            = NUDDC_PACING_DELTA_SIGMA_1ST;
            outParams.FeedbackCaptureFrames = NUDDC_DEFAULT_CAPTURE_FRAMES;
            outParams.FeedbackIirShiftK     = 5U;
            outParams.StartMode             = NUDDC_START_EXPLICIT_FRAME;
            outParams.StartMarginFrames     = 6U;
            outParams.DebugEp0PollMs        = 0U;
            outParams.TargetAsioCpuIndex    = NUDDC_DEFAULT_ASIO_CPU;
            outParams.ZeroCopyMode          = 1U;
            outParams.FbUrbMs               = NUDDC_FB_URB_MS_AUTO;
            outParams.FbPhaseAlign          = 1U;
            outParams.FeedbackFilterMode    = NUDDC_FB_FILTER_ULTRAPURE_2;
            outParams.AsioSimdMode          = NUDDC_SIMD_SSE2;
            outParams.TelemetryMode         = NUDDC_TELEM_SILENT;
            outParams.RateChangePrerollMs   = static_cast<uint16_t>(NUDDC_DEFAULT_PREROLL_MS);
            outParams.ExtFlags              = static_cast<uint16_t>(NUDDC_EXT_REQ_DEFAULT_MASK);
            break;

        case TuningPreset::LowLatency:
            outParams.UrbMs                 = 1U;
            outParams.UrbQueueCount         = 2U;
            outParams.PacingMode            = NUDDC_PACING_DELTA_SIGMA_1ST;
            outParams.FeedbackCaptureFrames = NUDDC_DEFAULT_CAPTURE_FRAMES;
            outParams.FeedbackIirShiftK     = 3U;
            outParams.StartMode             = NUDDC_START_EXPLICIT_FRAME;
            outParams.StartMarginFrames     = 3U;
            outParams.DebugEp0PollMs        = 0U;
            outParams.TargetAsioCpuIndex    = NUDDC_DEFAULT_ASIO_CPU;
            outParams.ZeroCopyMode          = 1U;
            outParams.FbUrbMs               = NUDDC_FB_URB_MS_AUTO;
            outParams.FbPhaseAlign          = 1U;
            outParams.FeedbackFilterMode    = NUDDC_FB_FILTER_ULTRAPURE_2;
            outParams.AsioSimdMode          = NUDDC_SIMD_AVX2;
            outParams.TelemetryMode         = NUDDC_TELEM_SILENT;
            outParams.RateChangePrerollMs   = 0U;
            outParams.ExtFlags              = static_cast<uint16_t>(NUDDC_EXT_REQ_DEFAULT_MASK);
            break;

        case TuningPreset::Compat:
            outParams.UrbMs                 = 8U;
            outParams.UrbQueueCount         = 4U;
            outParams.PacingMode            = NUDDC_PACING_SIMPLE_CHUNK;
            outParams.FeedbackCaptureFrames = NUDDC_DEFAULT_CAPTURE_FRAMES;
            outParams.FeedbackIirShiftK     = 2U;
            outParams.StartMode             = NUDDC_START_ASAP;
            outParams.StartMarginFrames     = NUDDC_DEFAULT_START_MARGIN;
            outParams.DebugEp0PollMs        = 0U;
            outParams.TargetAsioCpuIndex    = NUDDC_DEFAULT_ASIO_CPU;
            outParams.ZeroCopyMode          = 0U;
            outParams.FbUrbMs               = 4U;
            outParams.FbPhaseAlign          = 0U;
            outParams.FeedbackFilterMode    = NUDDC_FB_FILTER_LEGACY_1ST;
            outParams.AsioSimdMode          = NUDDC_SIMD_AVX2;
            outParams.TelemetryMode         = NUDDC_TELEM_FULL;
            outParams.RateChangePrerollMs   = 0U;
            outParams.ExtFlags              = 0x0000U;
            break;
    }
}

void BuildLivePresetRequest(TuningPreset preset,
                            uint32_t sampleRateHz,
                            const NUDDC_TUNING_PARAMS& currentTuning,
                            bool keepTelemetry,
                            NUDDC_TUNING_PARAMS& outParams) {
    BuildPresetTuning(preset, sampleRateHz, outParams);
    /* Preserve user's explicit ASIO CPU pin (or auto default) across Sound Mode preset switches. */
    outParams.TargetAsioCpuIndex = currentTuning.TargetAsioCpuIndex;
    if (keepTelemetry) {
        outParams.TelemetryMode = currentTuning.TelemetryMode;
    }
    outParams.ExtFlags = static_cast<uint16_t>(
        (outParams.ExtFlags & NUDDC_EXT_REQ_MASK) | NUDDC_EXT_REQ_PREROLL_EXPLICIT);
}

uint32_t PresetRecommendedBufferFrames(TuningPreset preset) {
    switch (preset) {
        case TuningPreset::UltraQuiet: return 0U;    /* auto: 1024/2048/4096 */
        case TuningPreset::Balanced:   return 0U;    /* auto: 1024/2048/4096 */
        case TuningPreset::LowLatency: return 256U;
        case TuningPreset::Compat:     return 1024U;
    }
    return 0U;
}

const char* PresetRecommendedBufferLabel(TuningPreset preset) {
    switch (preset) {
        case TuningPreset::UltraQuiet: return "auto (1024 @ <=48kHz, 2048 @ 88.2/96kHz, 4096 @ >=176.4kHz)";
        case TuningPreset::Balanced:   return "auto (1024 @ <=48kHz, 2048 @ 88.2/96kHz, 4096 @ >=176.4kHz)";
        case TuningPreset::LowLatency: return "256 frames";
        case TuningPreset::Compat:     return "1024 frames (compatibility / reference preset)";
    }
    return "auto";
}

uint32_t GetMaxAsioCpuIndex() {
    DWORD cpuCount = GetActiveProcessorCount(static_cast<WORD>(0));
    if (cpuCount == 0U) {
        cpuCount = 64U;
    } else if (cpuCount > 64U) {
        cpuCount = 64U;
    }
    return static_cast<uint32_t>(cpuCount - 1U);
}

/* =========================================================================
 * Diagnostic Validation & Classification Helpers
 * ========================================================================= */

KernelIoctlProbeResult ClassifyKernelIoctlProbes(bool leaseProbeOk,
                                                 DWORD leaseProbeWinErr,
                                                 const std::string& leaseProbeErr,
                                                 bool hasAsioInfo,
                                                 DWORD asioInfoWinErr,
                                                 const std::string& asioInfoErr) {
    KernelIoctlProbeResult res{};

    if (leaseProbeOk && hasAsioInfo) {
        res.status = KernelIoctlProbeStatus::BothActive;
        res.ok = true;
        res.message = "Kernel IOCTLs: TelemetryLease (0x807) + Live ASIO Info (0x808) ACTIVE.";
        return res;
    }

    if (!leaseProbeOk && leaseProbeWinErr == ERROR_INVALID_FUNCTION) {
        res.status = KernelIoctlProbeStatus::LegacyPreV21;
        res.ok = false;
        res.message = "Kernel IOCTLs: legacy driver running (IOCTL 0x807 unsupported). Upgrade via GUI.";
        return res;
    }

    if (leaseProbeOk && !hasAsioInfo) {
        res.status = KernelIoctlProbeStatus::OnlyLeaseActive;
        res.ok = false;
        res.message = "Kernel IOCTLs: TelemetryLease (0x807) active, but IOCTL 0x808 (GetAsioInfo) unavailable (older driver build).";
        return res;
    }

    StackBuf<512> sb;
    if (!leaseProbeOk && hasAsioInfo) {
        res.status = KernelIoctlProbeStatus::LeaseProbeErrorOnly;
        res.ok = false;
        sb.PutStr("Kernel IOCTLs: IOCTL 0x808 active, but IOCTL 0x807 probe returned error ")
          .PutU32(static_cast<uint32_t>(leaseProbeWinErr))
          .PutStr(" (")
          .PutStr(leaseProbeErr.empty() ? "unknown" : leaseProbeErr.c_str())
          .PutStr(").");
        res.message = sb.ToString();
        return res;
    }

    res.status = KernelIoctlProbeStatus::BothFailed;
    res.ok = false;
    sb.PutStr("Kernel IOCTLs: IOCTL 0x807 probe failed (err=")
      .PutU32(static_cast<uint32_t>(leaseProbeWinErr))
      .PutStr(": ")
      .PutStr(leaseProbeErr.empty() ? "unknown" : leaseProbeErr.c_str())
      .PutStr(") and IOCTL 0x808 failed (err=")
      .PutU32(static_cast<uint32_t>(asioInfoWinErr))
      .PutStr(": ")
      .PutStr(asioInfoErr.empty() ? "unknown" : asioInfoErr.c_str())
      .PutStr(").");
    res.message = sb.ToString();
    return res;
}

bool IsCompatPresetTuning(const NUDDC_TUNING_PARAMS& tuning) noexcept {
    const uint16_t persistExt = static_cast<uint16_t>(tuning.ExtFlags & NUDDC_EXT_REQ_PERSIST_MASK);
    const bool prerollClamped = (tuning.ClampedFlags & NUDDC_CLAMP_PREROLL_MS) != 0U;
    return (tuning.UrbMs == 8U) &&
           (tuning.UrbQueueCount == 4U) &&
           (tuning.ZeroCopyMode == 0U) &&
           (tuning.FbUrbMs == 4U) &&
           (tuning.FbPhaseAlign == 0U) &&
           (tuning.FeedbackFilterMode == NUDDC_FB_FILTER_LEGACY_1ST) &&
           (tuning.PacingMode == NUDDC_PACING_SIMPLE_CHUNK) &&
           (tuning.FeedbackIirShiftK == 2U) &&
           (tuning.StartMode == NUDDC_START_ASAP) &&
           (tuning.AsioSimdMode == NUDDC_SIMD_AVX2) &&
           (persistExt == 0U) &&
           (prerollClamped || tuning.RateChangePrerollMs == 0U);
}

TelemetryModeDiagResult ClassifyTelemetryModeDiag(const NUDDC_TUNING_PARAMS& tuning) {
    TelemetryModeDiagResult res{};
    const bool leaseActive = (tuning.ExtFlags & NUDDC_EXT_STAT_TELEM_LEASE_ACTIVE) != 0U;
    if (tuning.TelemetryMode != NUDDC_TELEM_FULL || leaseActive) {
        res.status = TelemetryModeDiagStatus::SilentOrLeased;
        return res;
    }

    if (IsCompatPresetTuning(tuning)) {
        res.status = TelemetryModeDiagStatus::IntentionalCompatPreset;
        res.isInfo = true;
        res.message = "TelemetryMode=1 (Full) is active as part of the compatibility ('compat') preset. "
                      "Switch to 'ultra-quiet' or run 'nuddc-ctl tune --telem 0' to restore silent mode.";
        return res;
    }

    res.status = TelemetryModeDiagStatus::UnexpectedLatchedFull;
    res.isWarn = true;
    res.message = "TelemetryMode=1 (Full) is permanently latched ON without a TelemetryLease! "
                  "Run 'nuddc-ctl tune --telem 0' to restore silent mode.";
    return res;
}

TuningClampsDiagResult ClassifyTuningClampsDiag(uint32_t streamOwner,
                                                uint32_t streamState,
                                                uint32_t sampleRateHz,
                                                const NUDDC_TUNING_PARAMS& tuning) {
    TuningClampsDiagResult res{};
    const uint32_t flags = tuning.ClampedFlags;
    if (flags == 0U) {
        res.status  = TuningClampsDiagStatus::None;
        res.isOk    = true;
        res.message = "No tuning parameters clamped.";
        return res;
    }

    auto formatClampMsg = [&](const char* label) -> std::string {
        StackBuf<384> sb;
        sb.PutStr(label).PutStr(" (");
        FormatClampedFlagsTo(sb, flags);
        sb.PutStr("): UrbMs ").PutU32(tuning.UrbMs).PutStr("->").PutU32(tuning.EffectiveUrbMs)
          .PutStr(", Queue ").PutU32(tuning.UrbQueueCount).PutStr("->").PutU32(tuning.EffectiveQueueCount)
          .PutStr(", FbUrb ").PutU32(tuning.FbUrbMs).PutStr("->").PutU32(tuning.EffectiveFbUrbMs)
          .PutStr(", IirK ").PutU32(tuning.FeedbackIirShiftK).PutStr("->").PutU32(tuning.EffectiveIirShiftK)
          .PutStr(", Preroll=").PutU32(static_cast<uint32_t>(tuning.RateChangePrerollMs)).PutStr("ms.");
        return sb.ToString();
    };

    const auto isValidHighRateIirClamp = [&]() -> bool {
        if ((flags & NUDDC_CLAMP_IIR_SHIFT_K) == 0U) {
            return true;
        }
        if (sampleRateHz < 352800U) {
            return false;
        }
        const uint32_t expectedMaxK =
            (tuning.FeedbackFilterMode == NUDDC_FB_FILTER_ULTRAPURE_2)
                ? ((sampleRateHz >= 705600U) ? 4U : 5U)
                : 3U;
        return (tuning.FeedbackIirShiftK > expectedMaxK &&
                tuning.EffectiveIirShiftK >= 3U &&
                tuning.EffectiveIirShiftK <= expectedMaxK);
    };

    const uint32_t waveRtExpectedMask =
        NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_QUEUE_COUNT |
        NUDDC_CLAMP_PREROLL_MS | NUDDC_CLAMP_PACING_MODE | NUDDC_CLAMP_ZERO_COPY |
        NUDDC_CLAMP_FB_URB_MS |
        ((sampleRateHz >= 352800U) ? NUDDC_CLAMP_IIR_SHIFT_K : 0U);
    const bool isIdleWaveRtClamp =
        (streamOwner == NUDDC_OWNER_NONE &&
         streamState != NUDDC_STATE_RUNNING &&
         (flags & NUDDC_CLAMP_WAVERT_BUFFER) != 0U &&
         (flags & ~waveRtExpectedMask) == 0U &&
         isValidHighRateIirClamp());
    const bool isExpectedWaveRtClamp =
        isIdleWaveRtClamp ||
        (streamOwner == NUDDC_OWNER_WASAPI &&
         ((flags & (NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_PREROLL_MS | NUDDC_CLAMP_ZERO_COPY | NUDDC_CLAMP_PACING_MODE)) != 0U) &&
         (flags & ~waveRtExpectedMask) == 0U &&
         ((flags & NUDDC_CLAMP_WAVERT_BUFFER) != 0U ||
          ((flags & (NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_QUEUE_COUNT)) == 0U &&
           ((flags & NUDDC_CLAMP_PREROLL_MS) == 0U ||
            tuning.RateChangePrerollMs <= NUDDC_MAX_WASAPI_EXCL_PREROLL_MS))) &&
         isValidHighRateIirClamp());
    if (isExpectedWaveRtClamp) {
        res.status  = TuningClampsDiagStatus::ExpectedWaveRtClamp;
        res.isOk    = true;
        res.message = formatClampMsg(isIdleWaveRtClamp
                                         ? "WaveRT period auto-clamp (idle)"
                                         : "WaveRT period auto-clamp active");
        return res;
    }

    const bool sparseFbActive = (tuning.ExtFlags & NUDDC_EXT_STAT_FB_SPARSE_ACTIVE) != 0U;

    /* High-rate hardware safety auto-clamps (>= 352.8 kHz): validate every clamped bit */
    const uint32_t highRateAllowedMask =
        NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_QUEUE_COUNT | NUDDC_CLAMP_IIR_SHIFT_K |
        NUDDC_CLAMP_FB_URB_MS | NUDDC_CLAMP_PACING_MODE | NUDDC_CLAMP_ZERO_COPY |
        ((streamOwner == NUDDC_OWNER_WASAPI) ? NUDDC_CLAMP_PREROLL_MS : 0U);
    if (sampleRateHz >= 352800U && (flags & ~highRateAllowedMask) == 0U) {
        bool allValid = true;
        if ((flags & NUDDC_CLAMP_PREROLL_MS) != 0U &&
            tuning.RateChangePrerollMs > NUDDC_MAX_WASAPI_EXCL_PREROLL_MS) {
            allValid = false;
        }
        if (allValid && (flags & NUDDC_CLAMP_URB_MS) != 0U) {
            if (sampleRateHz >= 705600U) {
                allValid = allValid && (tuning.UrbMs > 1U && tuning.EffectiveUrbMs == 1U);
            } else {
                const bool ok8 = (tuning.EffectiveUrbMs == 8U && tuning.UrbMs > 8U);
                const bool ok4 = (tuning.EffectiveUrbMs == 4U && tuning.UrbMs > 4U);
                allValid = allValid && (ok8 || ok4);
            }
        }
        if (allValid && (flags & NUDDC_CLAMP_QUEUE_COUNT) != 0U) {
            const uint32_t expectedMaxQ =
                (sampleRateHz < 705600U && tuning.EffectiveUrbMs == 8U) ? 3U : 4U;
            allValid = allValid &&
                       (tuning.UrbQueueCount > expectedMaxQ &&
                        tuning.EffectiveQueueCount == expectedMaxQ);
        }
        if (allValid && (flags & NUDDC_CLAMP_IIR_SHIFT_K) != 0U) {
            allValid = allValid && isValidHighRateIirClamp();
        }
        if (allValid && (flags & NUDDC_CLAMP_FB_URB_MS) != 0U) {
            const bool ultraFbClamp =
                (sampleRateHz >= 705600U && tuning.FbUrbMs > 4U && tuning.EffectiveFbUrbMs == 4U);
            const bool sparseFbClamp = (sparseFbActive && tuning.EffectiveFbUrbMs == 16U);
            allValid = allValid && (ultraFbClamp || sparseFbClamp);
        }
        if (allValid && (flags & NUDDC_CLAMP_PACING_MODE) != 0U) {
            allValid = allValid &&
                       (tuning.PacingMode == NUDDC_PACING_INFRA_BLK16 &&
                        tuning.EffectiveUrbMs < 16U);
        }
        if (allValid) {
            if ((flags & NUDDC_CLAMP_PREROLL_MS) != 0U) {
                res.status  = TuningClampsDiagStatus::ExpectedWaveRtClamp;
                res.isOk    = true;
                res.message = formatClampMsg("WaveRT period auto-clamp active");
            } else {
                res.status  = TuningClampsDiagStatus::ExpectedHighRateClamp;
                res.isInfo  = true;
                res.message = formatClampMsg("High-rate safety auto-clamp active");
            }
            return res;
        }
    }

    /* Runtime feature auto-clamps (< 352.8 kHz: Blk16 <16ms, non-32bit ZeroCopy, Sparse FB) */
    const uint32_t featureAutoMask =
        NUDDC_CLAMP_PACING_MODE | NUDDC_CLAMP_ZERO_COPY | NUDDC_CLAMP_FB_URB_MS;
    if ((flags & ~featureAutoMask) == 0U) {
        bool allValid = true;
        if ((flags & NUDDC_CLAMP_PACING_MODE) != 0U) {
            allValid = allValid &&
                       (tuning.PacingMode == NUDDC_PACING_INFRA_BLK16 &&
                        tuning.EffectiveUrbMs < 16U);
        }
        if ((flags & NUDDC_CLAMP_FB_URB_MS) != 0U) {
            allValid = allValid && (sparseFbActive && tuning.EffectiveFbUrbMs == 16U);
        }
        if (allValid) {
            res.status  = TuningClampsDiagStatus::ExpectedFeatureClamp;
            res.isOk    = true;
            res.message = formatClampMsg("Runtime feature auto-clamp active");
            return res;
        }
    }

    res.status  = TuningClampsDiagStatus::UnexpectedWarn;
    res.isWarn  = true;
    res.message = formatClampMsg("Active tuning clamps");
    return res;
}

/* =========================================================================
 * CU-T1-2: Live ASIO CPU & OS4-1 CPU Topology Diagnostics (Generic xHCI)
 * ========================================================================= */

namespace {

void PutCpuMaskHex(StrBuf& sb, uint64_t mask, uint32_t logicalCpuCount) noexcept {
    uint32_t width = 1U;
    if (logicalCpuCount > 0U) {
        width = (logicalCpuCount + 3U) / 4U;
        if (width < 1U) width = 1U;
        if (width > 16U) width = 16U;
    }
    sb.PutStr("0x").PutHex(mask, true, width);
}

void PutCpuIndexList(StrBuf& sb, uint64_t mask) noexcept {
    bool     first = true;
    uint32_t i     = 0U;
    while (i < 64U) {
        if ((mask & (1ULL << i)) == 0ULL) {
            ++i;
            continue;
        }
        const uint32_t runStart = i;
        while ((i + 1U) < 64U && (mask & (1ULL << (i + 1U))) != 0ULL) {
            ++i;
        }
        const uint32_t runEnd = i;
        if (!first) {
            sb.PutStr(", ");
        }
        sb.PutChar('#').PutU32(runStart);
        if (runEnd > runStart) {
            sb.PutStr("-#").PutU32(runEnd);
        }
        first = false;
        ++i;
    }
}

uint32_t SelectPreferredAsioCpu(const CpuTopologySnapshot& topo,
                                uint32_t expectedDpcCore) noexcept {
    uint64_t pool = (topo.pCoreMask != 0ULL)
                        ? topo.pCoreMask
                        : ((topo.affinityOk && topo.sysAffinityMask != 0ULL) ? topo.sysAffinityMask : 0ULL);
    if (topo.affinityOk && topo.sysAffinityMask != 0ULL) {
        pool &= topo.sysAffinityMask;
    }
    if (topo.logicalCpuCount > 0U && topo.logicalCpuCount < 64U) {
        pool &= ((1ULL << topo.logicalCpuCount) - 1ULL);
    }
    pool &= ~topo.parkedMask;
    pool &= ~1ULL; /* Exclude OS timer CPU #0 */
    if (expectedDpcCore < 64U) {
        pool &= ~(1ULL << expectedDpcCore);
    }

    /* Prefer lowest unparked P-Core >= #2 (avoids #0/#1 SMT sibling pair), else #1. */
    for (uint32_t i = 2U; i < 64U; ++i) {
        if ((pool & (1ULL << i)) != 0ULL) {
            return i;
        }
    }
    if ((pool & 2ULL) != 0ULL) {
        return 1U;
    }

    constexpr uint32_t kPreferredSeparatedCpu = 2U;
    return (expectedDpcCore == kPreferredSeparatedCpu)
               ? ((topo.logicalCpuCount >= 4U) ? 3U : 1U)
               : kPreferredSeparatedCpu;
}

void PutTargetCpuTag(StrBuf& sb, uint32_t targetCpu) noexcept {
    if (targetCpu == NUDDC_CPU_UNCHANGED) {
        sb.PutStr("auto");
    } else {
        sb.PutChar('#').PutU32(targetCpu);
    }
}

}  // namespace

AsioCpuDiagSeverity ClassifyLiveAsioCpuDiag(bool streamRunning,
                                            bool activeOwner,
                                            uint32_t activeCpu,
                                            uint32_t targetCpu,
                                            uint32_t expectedDpcCore,
                                            uint32_t logicalCpuCount) noexcept {
    if (!streamRunning || !activeOwner) {
        return AsioCpuDiagSeverity::Ok;
    }
    /* Public Edition ABI sentinel: 0xFFFFFFFF = worker startup pending/unmapped (not corrupt). */
    if (activeCpu == NUDDC_CPU_UNCHANGED) {
        return AsioCpuDiagSeverity::Ok;
    }
    if (activeCpu >= 64U) {
        return AsioCpuDiagSeverity::Warn;
    }
    /* Trap 2A: OS #0 / xHCI DPC collision ALWAYS precedes activeCpu == targetCpu,
     * gated on >=3 logical CPUs (or unknown == 0) to match EvaluateCpuTopologyDiag. */
    if ((logicalCpuCount == 0U || logicalCpuCount >= 3U) &&
        (activeCpu == 0U || (expectedDpcCore < 64U && activeCpu == expectedDpcCore))) {
        return AsioCpuDiagSeverity::Warn;
    }
    if (targetCpu == NUDDC_CPU_UNCHANGED || activeCpu == targetCpu) {
        return AsioCpuDiagSeverity::Ok;
    }
    return AsioCpuDiagSeverity::Info;
}

bool TryResolvePinnedSingleCpuFromMask(uint64_t affinityMask,
                                       uint32_t& outCpuIndex) noexcept {
    outCpuIndex = 0U;
    if (affinityMask == 0ULL || (affinityMask & (affinityMask - 1ULL)) != 0ULL) {
        return false;
    }
    uint32_t idx = 0U;
    uint64_t m   = affinityMask;
    while ((m & 1ULL) == 0ULL) {
        m >>= 1;
        ++idx;
    }
    if (idx >= 64U) {
        return false;
    }
    outCpuIndex = idx;
    return true;
}

CpuTopologySnapshot QueryCpuTopologySnapshot() {
    CpuTopologySnapshot snap{};

    /* 1. Process / system affinity masks (Group 0; multi-group >64 CPU returns procMask == 0) */
    DWORD_PTR procMask = 0;
    DWORD_PTR sysMask  = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) != FALSE &&
        procMask != 0) {
        snap.affinityOk       = true;
        snap.procAffinityMask = static_cast<uint64_t>(procMask);
        snap.sysAffinityMask  = static_cast<uint64_t>(sysMask);
    }

    const DWORD activeGrp0 = GetActiveProcessorCount(static_cast<WORD>(0));
    if (activeGrp0 > 0U) {
        snap.logicalCpuCount = (activeGrp0 > 64U) ? 64U : static_cast<uint32_t>(activeGrp0);
    }

    /* 2. Dynamically resolve GetSystemCpuSetInformation (Win10+) for hybrid classes & Parked=1 */
    using FnGetSystemCpuSetInformation = BOOL(WINAPI*)(
        PSYSTEM_CPU_SET_INFORMATION Information,
        ULONG BufferLength,
        PULONG ReturnedLength,
        HANDLE Process,
        ULONG Flags);

    HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
    const FnGetSystemCpuSetInformation pGetCpuSets =
        (hKernel32 != nullptr)
            ? reinterpret_cast<FnGetSystemCpuSetInformation>(
                  GetProcAddress(hKernel32, "GetSystemCpuSetInformation"))
            : nullptr;

    if (pGetCpuSets != nullptr) {
        ULONG            retLen = 0U;
        HeapBuf<uint8_t> buf;
        BOOL             ok = FALSE;
        for (int attempt = 0; attempt < 2; ++attempt) {
            retLen = 0U;
            (void)pGetCpuSets(nullptr, 0U, &retLen, GetCurrentProcess(), 0U);
            if (retLen == 0U || retLen > (4U * 1024U * 1024U) || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
                break;
            }
            if (!buf.AllocZero(retLen)) {
                break;
            }
            ok = pGetCpuSets(
                reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf.Data()),
                retLen,
                &retLen,
                GetCurrentProcess(),
                0U);
            if (ok != FALSE || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
                break;
            }
        }

        if (ok != FALSE && retLen > 0U && retLen <= buf.Size()) {
            struct CpuRec {
                uint8_t logicalIdx;
                uint8_t effClass;
                bool    parked;
            };
            CpuRec  recs[64]{};
            size_t  recCount = 0U;
            uint8_t minEff   = 0xFFU;
            uint8_t maxEff   = 0x00U;

            size_t offset = 0U;
            while (offset + sizeof(DWORD) * 2U <= static_cast<size_t>(retLen)) {
                const auto* entry = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf.Data() + offset);
                if (static_cast<size_t>(entry->Size) < sizeof(DWORD) * 2U ||
                    static_cast<size_t>(entry->Size) > static_cast<size_t>(retLen) - offset) {
                    break;
                }
                if (entry->Type == CpuSetInformation &&
                    static_cast<size_t>(entry->Size) >= sizeof(SYSTEM_CPU_SET_INFORMATION) &&
                    entry->CpuSet.Group == 0U &&
                    entry->CpuSet.LogicalProcessorIndex < 64U &&
                    recCount < 64U) {
                    CpuRec& r    = recs[recCount++];
                    r.logicalIdx = entry->CpuSet.LogicalProcessorIndex;
                    r.effClass   = entry->CpuSet.EfficiencyClass;
                    r.parked     = (entry->CpuSet.AllFlags & SYSTEM_CPU_SET_INFORMATION_PARKED) != 0U;
                    if (r.effClass < minEff) minEff = r.effClass;
                    if (r.effClass > maxEff) maxEff = r.effClass;
                }
                offset += static_cast<size_t>(entry->Size);
            }

            if (recCount > 0U) {
                snap.cpuSetQueryOk = true;
                snap.isHybrid      = (maxEff > minEff);
                uint32_t maxIdxPlus1 = 0U;
                for (size_t i = 0U; i < recCount; ++i) {
                    const CpuRec&  r   = recs[i];
                    const uint64_t bit = 1ULL << static_cast<unsigned>(r.logicalIdx);
                    if (static_cast<uint32_t>(r.logicalIdx) + 1U > maxIdxPlus1) {
                        maxIdxPlus1 = static_cast<uint32_t>(r.logicalIdx) + 1U;
                    }
                    if (!snap.isHybrid || r.effClass == maxEff) {
                        snap.pCoreMask |= bit;
                    } else {
                        snap.eCoreMask |= bit;
                    }
                    if (r.parked) {
                        snap.parkedMask |= bit;
                    }
                }
                if (snap.logicalCpuCount == 0U || maxIdxPlus1 > snap.logicalCpuCount) {
                    snap.logicalCpuCount = (maxIdxPlus1 > 64U) ? 64U : maxIdxPlus1;
                }
            }
        }
    }

    if (snap.affinityOk && snap.sysAffinityMask != 0ULL) {
        if (!snap.cpuSetQueryOk) {
            snap.pCoreMask = snap.sysAffinityMask;
        }
        if (snap.logicalCpuCount == 0U) {
            uint32_t highestPlus1 = 0U;
            uint64_t m            = snap.sysAffinityMask;
            while (m != 0ULL) {
                ++highestPlus1;
                m >>= 1;
            }
            snap.logicalCpuCount = highestPlus1;
        }
    }

    /* 3. Query GetLogicalProcessorInformationEx(RelationCache) for Group 0 L2 cache clusters */
    DWORD            cacheBytes = 0U;
    HeapBuf<uint8_t> cacheBuf;
    BOOL             cacheOk = FALSE;
    for (int attempt = 0; attempt < 2; ++attempt) {
        cacheBytes = 0U;
        (void)GetLogicalProcessorInformationEx(RelationCache, nullptr, &cacheBytes);
        if (cacheBytes == 0U || cacheBytes > (4U * 1024U * 1024U) || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            break;
        }
        if (!cacheBuf.AllocZero(cacheBytes)) {
            break;
        }
        cacheOk = GetLogicalProcessorInformationEx(
            RelationCache,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(cacheBuf.Data()),
            &cacheBytes);
        if (cacheOk != FALSE || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            break;
        }
    }

    if (cacheOk != FALSE && cacheBytes > 0U && cacheBytes <= cacheBuf.Size()) {
        snap.cacheQueryOk = true;
        uint64_t allL2Masks[64]{};
        size_t   allL2Count = 0U;
        uint64_t eCoreL2Masks[64]{};
        size_t   eCoreL2Count = 0U;
        const size_t minCacheHdrSize =
            offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Cache) +
            offsetof(CACHE_RELATIONSHIP, GroupMask) +
            sizeof(GROUP_AFFINITY);

        size_t offset = 0U;
        while (offset + sizeof(DWORD) * 2U <= static_cast<size_t>(cacheBytes)) {
            const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                cacheBuf.Data() + offset);
            if (info->Size < sizeof(DWORD) * 2U ||
                offset + static_cast<size_t>(info->Size) > static_cast<size_t>(cacheBytes)) {
                break;
            }
            if (info->Relationship == RelationCache &&
                info->Size >= minCacheHdrSize &&
                info->Cache.Level == 2U &&
                (info->Cache.Type == CacheUnified || info->Cache.Type == CacheData)) {
                const WORD   grpCount   = (info->Cache.GroupCount == 0U) ? 1U : info->Cache.GroupCount;
                const size_t baseOffset =
                    offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Cache) +
                    offsetof(CACHE_RELATIONSHIP, GroupMask);
                for (WORD g = 0U; g < grpCount; ++g) {
                    const size_t maskEnd = baseOffset + (static_cast<size_t>(g) + 1U) * sizeof(GROUP_AFFINITY);
                    if (maskEnd > static_cast<size_t>(info->Size)) {
                        break;
                    }
                    const GROUP_AFFINITY& ga = (info->Cache.GroupCount == 0U)
                                                   ? info->Cache.GroupMask
                                                   : info->Cache.GroupMasks[g];
                    if (ga.Group == 0U && ga.Mask != 0U) {
                        const uint64_t m = static_cast<uint64_t>(ga.Mask);
                        (void)InsertSortedUniqueU64(allL2Masks, allL2Count, 64U, m);
                        if (snap.isHybrid && (m & snap.eCoreMask) != 0ULL) {
                            (void)InsertSortedUniqueU64(eCoreL2Masks, eCoreL2Count, 64U, m);
                        }
                    }
                }
            }
            offset += static_cast<size_t>(info->Size);
        }

        snap.totalL2Clusters = static_cast<uint32_t>(allL2Count);
        snap.eCoreL2Clusters.assign(eCoreL2Masks, eCoreL2Masks + eCoreL2Count);
    }

    return snap;
}

CpuTopologyDiagResult EvaluateCpuTopologyDiag(const CpuTopologySnapshot& topo,
                                              uint32_t targetAsioCpu,
                                              bool hasLiveAsioCpu,
                                              uint32_t liveAsioCpu,
                                              bool procMaskIsAsioHost,
                                              uint32_t expectedDpcCore) {
    CpuTopologyDiagResult res{};

    const bool     hasExplicitTarget = (targetAsioCpu != NUDDC_CPU_UNCHANGED);
    const uint32_t effTarget         = targetAsioCpu;
    const uint64_t targetBit         = (hasExplicitTarget && effTarget < 64U) ? (1ULL << effTarget) : 0ULL;
    const uint64_t liveBit           = (hasLiveAsioCpu && liveAsioCpu < 64U) ? (1ULL << liveAsioCpu) : 0ULL;

    /* Build concise Pure 7-bit ASCII topology descriptor */
    StackBuf<512> topoDesc;
    if (topo.isHybrid) {
        topoDesc.PutStr("Hybrid (P=");
        PutCpuMaskHex(topoDesc, topo.pCoreMask, topo.logicalCpuCount);
        topoDesc.PutStr(", E=");
        PutCpuMaskHex(topoDesc, topo.eCoreMask, topo.logicalCpuCount);
        if (!topo.eCoreL2Clusters.empty()) {
            topoDesc.PutStr(", E-L2=");
            constexpr size_t kMaxShownClusters = 8U;
            const size_t     shown             = (topo.eCoreL2Clusters.size() < kMaxShownClusters)
                                                     ? topo.eCoreL2Clusters.size()
                                                     : kMaxShownClusters;
            for (size_t i = 0U; i < shown; ++i) {
                if (i > 0U) {
                    topoDesc.PutChar('/');
                }
                PutCpuMaskHex(topoDesc, topo.eCoreL2Clusters[i], topo.logicalCpuCount);
            }
            if (topo.eCoreL2Clusters.size() > kMaxShownClusters) {
                topoDesc.PutStr(" (+")
                        .PutU64(static_cast<uint64_t>(topo.eCoreL2Clusters.size() - kMaxShownClusters))
                        .PutStr(" more)");
            }
        }
    } else {
        topoDesc.PutStr("Uniform (").PutU32(topo.logicalCpuCount).PutStr(" CPUs");
        if (topo.cacheQueryOk && topo.totalL2Clusters > 0U) {
            topoDesc.PutStr(", ").PutU32(topo.totalL2Clusters).PutStr(" L2 clusters");
        }
    }
    if (topo.parkedMask != 0ULL) {
        topoDesc.PutStr(" | parked: ");
        PutCpuIndexList(topoDesc, topo.parkedMask);
        const bool targetHitsParked = (targetBit != 0ULL) && ((topo.parkedMask & targetBit) != 0ULL);
        const bool liveHitsParked   = (liveBit != 0ULL) && ((topo.parkedMask & liveBit) != 0ULL);
        if (!targetHitsParked && !liveHitsParked) {
            topoDesc.PutStr(", avoided");
        }
    }
    topoDesc.PutChar(')');

    StackBuf<768> msg;
    msg.PutStr("CPU Topology (OS4-1): ").PutStr(topoDesc.CStr()).PutStr(" | ");

    /* 1. Explicit target ASIO CPU out of Group 0 / logical CPU range or unavailable in SysMask */
    const bool outOfGroup0Range =
        hasExplicitTarget &&
        (targetBit == 0ULL || (topo.logicalCpuCount > 0U && effTarget >= topo.logicalCpuCount));
    const bool missingFromSysMask =
        hasExplicitTarget &&
        topo.affinityOk &&
        topo.sysAffinityMask != 0ULL &&
        (targetBit == 0ULL || (topo.sysAffinityMask & targetBit) == 0ULL);
    if (outOfGroup0Range || missingFromSysMask) {
        res.status = CpuTopologyDiagStatus::TargetUnavailableInSystem;
        res.isWarn = true;
        msg.PutStr("Target ASIO CPU #").PutU32(effTarget);
        if (missingFromSysMask) {
            msg.PutStr(" is unavailable in SysMask=");
            PutCpuMaskHex(msg, topo.sysAffinityMask, topo.logicalCpuCount);
            msg.PutChar('!');
        } else if (targetBit == 0ULL) {
            msg.PutStr(" exceeds Group 0 limit (0..63)!");
        } else {
            msg.PutStr(" is out of range (").PutU32(topo.logicalCpuCount).PutStr(" CPUs)!");
        }
        res.summary = msg.ToString();
        return res;
    }

    /* 2. Explicit target ASIO CPU is parked */
    if (hasExplicitTarget &&
        topo.cpuSetQueryOk &&
        targetBit != 0ULL &&
        (topo.parkedMask & targetBit) != 0ULL) {
        res.status = CpuTopologyDiagStatus::TargetParked;
        res.isWarn = true;
        const bool isDarkPCore = topo.isHybrid && ((topo.pCoreMask & targetBit) != 0ULL);
        msg.PutStr("Target ASIO CPU #").PutU32(effTarget)
           .PutStr(" is PARKED (")
           .PutStr(isDarkPCore ? "dark P-Core" : "parked core")
           .PutStr("); select an unparked core!");
        res.summary = msg.ToString();
        return res;
    }

    /* 3. Live ASIO worker on parked core, E-Core, OS CPU #0, or xHCI DPC core.
     *    Evaluated strictly BEFORE Step 6 CliShellMaskExcluded so inherited CLI
     *    ProcMask (e.g. 0xFF0) never masks a real live audio-core collision. */
    if (hasLiveAsioCpu && liveBit != 0ULL) {
        if (topo.cpuSetQueryOk && (topo.parkedMask & liveBit) != 0ULL) {
            res.status = CpuTopologyDiagStatus::TargetParked;
            res.isWarn = true;
            msg.PutStr("Live ASIO worker running on PARKED CPU #").PutU32(liveAsioCpu)
               .PutStr(" (target ");
            PutTargetCpuTag(msg, targetAsioCpu);
            msg.PutStr(")!");
            res.summary = msg.ToString();
            return res;
        }
        if (topo.isHybrid && (topo.eCoreMask & liveBit) != 0ULL) {
            res.status = CpuTopologyDiagStatus::TargetOnECore;
            res.isWarn = true;
            msg.PutStr("Live ASIO worker silently demoted to E-Core CPU #").PutU32(liveAsioCpu)
               .PutStr(" (target ");
            PutTargetCpuTag(msg, targetAsioCpu);
            msg.PutStr(")!");
            res.summary = msg.ToString();
            return res;
        }
        if (topo.logicalCpuCount >= 3U &&
            (liveAsioCpu == 0U || (expectedDpcCore < 64U && liveAsioCpu == expectedDpcCore))) {
            res.status = CpuTopologyDiagStatus::TargetCollidesOsOrXhci;
            res.isWarn = true;
            if (liveAsioCpu == 0U) {
                if (expectedDpcCore == 0U) {
                    msg.PutStr("Live ASIO worker running on OS/xHCI DPC CPU #0 (target ");
                    PutTargetCpuTag(msg, targetAsioCpu);
                    msg.PutStr(")!");
                } else if (expectedDpcCore < 64U) {
                    msg.PutStr("Live ASIO worker running on OS timer CPU #0 (target ");
                    PutTargetCpuTag(msg, targetAsioCpu);
                    msg.PutStr("; collides with OS timer #0; xHCI DPC is #").PutU32(expectedDpcCore).PutStr(")!");
                } else {
                    msg.PutStr("Live ASIO worker running on OS timer CPU #0 (target ");
                    PutTargetCpuTag(msg, targetAsioCpu);
                    msg.PutStr(")!");
                }
            } else {
                msg.PutStr("Live ASIO worker running on CPU #").PutU32(liveAsioCpu)
                   .PutStr(" collides with xHCI DPC core #").PutU32(expectedDpcCore)
                   .PutStr(" (target ");
                PutTargetCpuTag(msg, targetAsioCpu);
                msg.PutStr(")!");
            }
            res.summary = msg.ToString();
            return res;
        }
    }

    /* 4. Explicit target ASIO CPU configured on an E-Core */
    if (hasExplicitTarget &&
        topo.isHybrid &&
        targetBit != 0ULL &&
        (topo.eCoreMask & targetBit) != 0ULL) {
        const uint32_t preferCpu = SelectPreferredAsioCpu(topo, expectedDpcCore);
        res.status = CpuTopologyDiagStatus::TargetOnECore;
        res.isWarn = true;
        msg.PutStr("Target ASIO CPU #").PutU32(effTarget)
           .PutStr(" is on an E-Core (prefer unparked P-Core #").PutU32(preferCpu).PutStr(").");
        res.summary = msg.ToString();
        return res;
    }

    /* 5. Explicit target ASIO CPU collides with OS timer (#0) or xHCI DPC core on >=3-CPU systems */
    if (hasExplicitTarget &&
        topo.logicalCpuCount >= 3U &&
        (effTarget == 0U || (expectedDpcCore < 64U && effTarget == expectedDpcCore))) {
        const uint32_t preferCpu = SelectPreferredAsioCpu(topo, expectedDpcCore);
        res.status = CpuTopologyDiagStatus::TargetCollidesOsOrXhci;
        res.isWarn = true;
        msg.PutStr("Target ASIO CPU #").PutU32(effTarget);
        if (expectedDpcCore == 0U) {
            msg.PutStr(" collides with OS/xHCI core #0 (prefer CPU #").PutU32(preferCpu).PutStr(").");
        } else if (expectedDpcCore < 64U) {
            msg.PutStr(" collides with OS/xHCI core (#0/#").PutU32(expectedDpcCore)
               .PutStr("; prefer CPU #").PutU32(preferCpu).PutStr(").");
        } else {
            msg.PutStr(" collides with OS timer core #0 (prefer CPU #").PutU32(preferCpu).PutStr(").");
        }
        res.summary = msg.ToString();
        return res;
    }

    const char* targetNote =
        (hasExplicitTarget && topo.isHybrid && targetBit != 0ULL && (topo.pCoreMask & targetBit) != 0ULL)
            ? " (unparked P-Core)"
            : "";

    /* 6. Process affinity mask excludes explicit target ASIO CPU */
    if (hasExplicitTarget &&
        topo.affinityOk &&
        topo.procAffinityMask != 0ULL &&
        targetBit != 0ULL &&
        (topo.procAffinityMask & targetBit) == 0ULL) {
        if (procMaskIsAsioHost) {
            const bool eCoreOnlyMask =
                topo.isHybrid && topo.pCoreMask != 0ULL && ((topo.procAffinityMask & topo.pCoreMask) == 0ULL);
            res.status = CpuTopologyDiagStatus::TargetExcludedByProcMask;
            res.isWarn = true;
            msg.PutStr("Target ASIO CPU #").PutU32(effTarget).PutStr(" excluded by ProcMask=");
            PutCpuMaskHex(msg, topo.procAffinityMask, topo.logicalCpuCount);
            if (eCoreOnlyMask) {
                msg.PutStr(" (silent E-Core process affinity demotion)");
            }
            msg.PutChar('!');
            res.summary = msg.ToString();
            return res;
        }

        res.status = CpuTopologyDiagStatus::CliShellMaskExcluded;
        res.isWarn = false;
        res.isInfo = true;
        msg.PutStr("Target=CPU #").PutU32(effTarget).PutStr(targetNote)
           .PutStr(" | CLI shell ProcMask=");
        PutCpuMaskHex(msg, topo.procAffinityMask, topo.logicalCpuCount);
        msg.PutStr(" (inherited from parent shell/GUI; live ASIO host affinity is enforced/verified inside player process).");
        res.summary = msg.ToString();
        return res;
    }

    /* 7. Healthy */
    res.status = CpuTopologyDiagStatus::Healthy;
    res.isWarn = false;
    res.isInfo = false;
    if (hasExplicitTarget) {
        msg.PutStr("Target=CPU #").PutU32(effTarget).PutStr(targetNote);
    } else {
        msg.PutStr("Target=auto (OS scheduler)");
    }
    if (hasLiveAsioCpu && liveBit != 0ULL) {
        msg.PutStr(" | Live=CPU #").PutU32(liveAsioCpu);
    }
    msg.PutChar('.');
    res.summary = msg.ToString();
    return res;
}

/* =========================================================================
 * [S-1 / RT6-1] QueryDosDeviceW & CfgMgr32 Multi-SZ / USB Device-ID Helpers
 * ========================================================================= */

bool InsertSortedUniqueU64(uint64_t* arr, size_t& count, size_t cap, uint64_t val) noexcept {
    if (arr == nullptr || cap == 0U) {
        return false;
    }
    size_t lo = 0U;
    size_t hi = count;
    while (lo < hi) {
        const size_t mid = lo + ((hi - lo) >> 1);
        if (arr[mid] < val) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    if (lo < count && arr[lo] == val) {
        return false;
    }
    if (count >= cap) {
        return false;
    }
    for (size_t i = count; i > lo; --i) {
        arr[i] = arr[i - 1U];
    }
    arr[lo] = val;
    ++count;
    return true;
}

bool ContainsAsciiCaseInsensitiveLen(const wchar_t* haystack,
                                     size_t haystackLen,
                                     const wchar_t* needle) noexcept {
    if (haystack == nullptr || needle == nullptr || needle[0] == L'\0') {
        return false;
    }
    const size_t needleLen = std::wcslen(needle);
    if (needleLen == 0U || needleLen > haystackLen) {
        return false;
    }
    const size_t limit = haystackLen - needleLen;
    for (size_t i = 0U; i <= limit; ++i) {
        bool match = true;
        for (size_t j = 0U; j < needleLen; ++j) {
            wchar_t ca = haystack[i + j];
            wchar_t cb = needle[j];
            if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
            if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
            if (ca != cb) {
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

bool SelectNuddcDosDeviceFromQueryBufferW(const wchar_t* dosBuf,
                                          size_t writtenChars,
                                          size_t bufCap,
                                          uint32_t targetIndex,
                                          std::wstring& outPath) {
    outPath.clear();
    if (dosBuf == nullptr || bufCap == 0U || writtenChars == 0U) {
        return false;
    }
    const size_t limit = (writtenChars <= bufCap) ? writtenChars : bufCap;
    uint32_t seenIdx = 0U;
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
                break;
            }
            const size_t   entryLen = end - pos;
            const wchar_t* entry    = dosBuf + pos;
            pos = end + 1U;

            if (entryLen == 0U ||
                !ContainsAsciiCaseInsensitiveLen(entry, entryLen, kNuddcDosDeviceGuidSuffix)) {
                continue;
            }
            const bool isPriority =
                ContainsAsciiCaseInsensitiveLen(entry, entryLen, kNuddcPriorityVidPid);
            if ((pass == 0 && !isPriority) || (pass == 1 && isPriority)) {
                continue;
            }
            if (seenIdx == targetIndex) {
                outPath.reserve(4U + entryLen);
                outPath.assign(L"\\\\?\\", 4U);
                outPath.append(entry, entryLen);
                return true;
            }
            ++seenIdx;
        }
    }
    return false;
}

bool IsCmListSizeValid(ULONG listChars) noexcept {
    return listChars > 0UL && listChars <= kCmMaxListChars;
}

bool ParseMultiSzListW(const wchar_t* multiSz,
                       size_t bufferChars,
                       std::vector<std::wstring>& outEntries) {
    outEntries.clear();
    if (multiSz == nullptr || bufferChars == 0U || bufferChars > static_cast<size_t>(kCmMaxListChars)) {
        return false;
    }

    std::vector<std::wstring> parsed;
    size_t pos = 0U;
    while (pos < bufferChars) {
        if (multiSz[pos] == L'\0') {
            break;
        }
        size_t end = pos;
        while (end < bufferChars && multiSz[end] != L'\0') {
            ++end;
        }
        if (end == bufferChars) {
            /* Entry is not NUL-terminated within bufferChars (malformed/truncated). */
            return false;
        }
        parsed.emplace_back(multiSz + pos, end - pos);
        pos = end + 1U;
    }

    outEntries = std::move(parsed);
    return true;
}

bool SelectMultiSzEntryW(const wchar_t* multiSz,
                         size_t bufferChars,
                         uint32_t targetIndex,
                         std::wstring& outEntry) {
    outEntry.clear();
    if (multiSz == nullptr || bufferChars == 0U || bufferChars > static_cast<size_t>(kCmMaxListChars)) {
        return false;
    }

    size_t pos = 0U;
    uint32_t idx = 0U;
    while (pos < bufferChars) {
        if (multiSz[pos] == L'\0') {
            return false;
        }
        size_t end = pos;
        while (end < bufferChars && multiSz[end] != L'\0') {
            ++end;
        }
        if (end == bufferChars) {
            return false;
        }
        if (idx == targetIndex) {
            outEntry.assign(multiSz + pos, end - pos);
            return true;
        }
        ++idx;
        pos = end + 1U;
    }
    return false;
}

bool IsNuDdcParentUsbDeviceIdW(const std::wstring& deviceId) noexcept {
    if (deviceId.empty()) {
        return false;
    }
    return ContainsAsciiCaseInsensitive(deviceId.c_str(), L"VID_20B1&PID_3066") &&
           !ContainsAsciiCaseInsensitive(deviceId.c_str(), L"&MI_");
}

bool CollectNuDdcParentUsbDeviceIdsW(const wchar_t* multiSz,
                                     size_t bufferChars,
                                     std::vector<std::wstring>& outDeviceIds) {
    outDeviceIds.clear();
    std::vector<std::wstring> allIds;
    if (!ParseMultiSzListW(multiSz, bufferChars, allIds)) {
        return false;
    }
    for (std::wstring& id : allIds) {
        if (IsNuDdcParentUsbDeviceIdW(id)) {
            outDeviceIds.push_back(std::move(id));
        }
    }
    return true;
}

std::string FormatMissingInterfaceDiagnosis(uint32_t deviceIndex,
                                            bool foundPresentUsbDevice,
                                            const std::string& serviceName) {
    if (deviceIndex > 0U) {
        StackBuf<160> sb;
        sb.PutStr("WATERFALL NU-DDC custom driver device index ")
          .PutU32(deviceIndex)
          .PutStr(" not found (verify device count and nuddc_drv.sys binding).");
        return sb.ToString();
    }
    if (!foundPresentUsbDevice) {
        return "WATERFALL NU-DDC (USB\\VID_20B1&PID_3066) is not connected. "
               "Check USB cable/power and verify nuddc_drv.sys is bound.";
    }

    const char* svc = serviceName.empty() ? "none" : serviceName.c_str();
    StackBuf<320> msg;
    if (StartsWithI(svc, "xmosusbaudio") ||
        StartsWithI(svc, "tusbaudio")) {
        msg.PutStr("WATERFALL NU-DDC (VID_20B1&PID_3066) is connected, but currently bound to "
                   "a vendor/OEM USB Audio driver (Service=")
           .PutStr(svc)
           .PutStr("). Switch to nuddc_drv.sys (Direct or Hybrid) first.");
        return msg.ToString();
    }
    if (EqI(svc, "usbaudio2") ||
        EqI(svc, "usbaudio") ||
        EqI(svc, "usbccgp")) {
        msg.PutStr("WATERFALL NU-DDC (VID_20B1&PID_3066) is connected, but currently bound to "
                   "Windows inbox driver (Service=")
           .PutStr(svc)
           .PutStr("). Switch to nuddc_drv.sys first.");
        return msg.ToString();
    }
    if (EqI(svc, "nuddc_drv")) {
        return "WATERFALL NU-DDC is bound to nuddc_drv.sys, but GUID_DEVINTERFACE_NUDDC is "
               "not active (device may be stopped, disabled, or failed to start in Device Manager).";
    }
    msg.PutStr("WATERFALL NU-DDC (VID_20B1&PID_3066) is connected with Service=")
       .PutStr(svc)
       .PutStr(" (not nuddc_drv.sys). Verify driver binding.");
    return msg.ToString();
}

bool EnumeratePresentUsbDeviceIdsW(std::vector<wchar_t>& outMultiSz, ULONG& outChars) {
    outMultiSz.clear();
    outChars = 0UL;

    HeapBuf<wchar_t> tmp;
    ULONG chars = 0UL;
    if (!EnumeratePresentUsbDeviceIdsHeap(tmp, chars) || tmp.Empty()) {
        return false;
    }
    const size_t total = static_cast<size_t>(chars) + 2U;
    outMultiSz.assign(tmp.Data(), tmp.Data() + total);
    outMultiSz[static_cast<size_t>(chars)] = L'\0';
    outMultiSz[static_cast<size_t>(chars) + 1U] = L'\0';
    outChars = chars;
    return true;
}

}  // namespace nuddc
