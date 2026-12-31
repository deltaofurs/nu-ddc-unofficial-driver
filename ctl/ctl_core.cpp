/* SPDX-License-Identifier: GPL-3.0-only */
#include <windows.h>
#include <cfgmgr32.h>
#include <winioctl.h>

#include "ctl_core.h"

#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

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

std::string FormatAsioBatchSummaryCore(const NUDDC_TUNING_PARAMS& tuning,
                                       uint32_t sampleRateHz,
                                       uint32_t bufFrames,
                                       uint32_t ringCap,
                                       const char* snapLabel) {
    const uint32_t batchCode = NUDDC_EXT_GET_BATCH_CODE(tuning.ExtFlags);
    const uint32_t reqMult   = NUDDC_ASIO_BATCH_CODE_TO_MULT(batchCode);
    if (reqMult <= 1U) {
        return "1x";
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
            char buf[128]{};
            std::snprintf(buf, sizeof(buf),
                          "%ux -> eff %ux (%s; playback-only, DAW not recommended)",
                          reqMult, effMult, snapLabel);
            return buf;
        }
    }
    char buf[96]{};
    std::snprintf(buf, sizeof(buf), "%ux (playback-only; DAW not recommended)", reqMult);
    return buf;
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

    std::vector<wchar_t> dosBuf;
    size_t usedCap      = 0U;
    size_t writtenChars = 0U;

    for (size_t tier = 0U; tier < 4U; ++tier) {
        const size_t capChars = kCapTiersChars[tier];
        dosBuf.assign(capChars, L'\0');
        const DWORD res = QueryDosDeviceW(nullptr, dosBuf.data(), static_cast<DWORD>(capChars));
        if (res > 0U) {
            usedCap      = capChars;
            writtenChars = (static_cast<size_t>(res) <= capChars) ? static_cast<size_t>(res) : capChars;
            dosBuf[usedCap - 1U] = L'\0';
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
            const size_t   entryPos = pos;
            const size_t   entryLen = end - pos;
            const wchar_t* entry    = dosBuf.data() + entryPos;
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

    std::vector<wchar_t> multiSz;
    ULONG listChars = 0UL;
    if (EnumeratePresentUsbDeviceIdsW(multiSz, listChars) && !multiSz.empty() && listChars > 1UL) {
        std::vector<std::wstring> nuIds;
        if (CollectNuDdcParentUsbDeviceIdsW(multiSz.data(), static_cast<size_t>(listChars), nuIds)) {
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
    char prefix[64]{};
    std::snprintf(prefix, sizeof(prefix), "Win32 error %lu (0x%lX)",
                  static_cast<unsigned long>(err),
                  static_cast<unsigned long>(err));
    std::string out(prefix);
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
    std::vector<wchar_t> ifaceList;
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
            char capBuf[128]{};
            std::snprintf(capBuf, sizeof(capBuf),
                          "CM_Get_Device_Interface_List_SizeW exceeded safety cap (%lu > %lu chars).",
                          static_cast<unsigned long>(listChars),
                          static_cast<unsigned long>(kCmMaxListChars));
            outError = capBuf;
            return false;
        }
        if (listChars <= 1UL) {
            ifaceList.clear();
            cr = CR_SUCCESS;
            break;
        }

        ifaceList.assign(static_cast<size_t>(listChars) + 2U, L'\0');
        cr = CM_Get_Device_Interface_ListW(
            &ifaceGuid,
            nullptr,
            ifaceList.data(),
            listChars,
            CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (cr == CR_SUCCESS) {
            ifaceList[static_cast<size_t>(listChars)] = L'\0';
            ifaceList[static_cast<size_t>(listChars) + 1U] = L'\0';
            break;
        }
        if (cr != CR_BUFFER_SMALL) {
            break;
        }
    }

    if (cr != CR_SUCCESS) {
        lastWin32Error_ = CM_MapCrToWin32Err(cr, ERROR_GEN_FAILURE);
        char crBuf[96]{};
        std::snprintf(crBuf, sizeof(crBuf),
                      "CM_Get_Device_Interface_ListW failed (CR=0x%lX): ",
                      static_cast<unsigned long>(cr));
        outError = std::string(crBuf) + FormatWin32Error(lastWin32Error_);
        return false;
    }

    std::wstring wPath;
    if (ifaceList.empty() ||
        !SelectMultiSzEntryW(ifaceList.data(), static_cast<size_t>(listChars), deviceIndex, wPath)) {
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
        char buf[128]{};
        std::snprintf(buf, sizeof(buf),
                      "%s returned unexpected size %lu (expected %lu).",
                      ioctlName,
                      static_cast<unsigned long>(bytesReturned),
                      static_cast<unsigned long>(outSize));
        outError = buf;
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

std::string FormatAsioBatchSummary(const NUDDC_TUNING_PARAMS& tuning,
                                   uint32_t sampleRateHz,
                                   bool hasPrefBuf,
                                   uint32_t prefBufFrames) {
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
    return FormatAsioBatchSummaryCore(tuning, sampleRateHz, bufFrames, ringCap, "ring headroom snap");
}

std::string FormatAsioBatchSummaryLive(const NUDDC_TUNING_PARAMS& tuning,
                                       uint32_t sampleRateHz,
                                       uint32_t activeBufFrames,
                                       uint32_t activeRingCap) {
    return FormatAsioBatchSummaryCore(tuning, sampleRateHz, activeBufFrames, activeRingCap, "live ring headroom");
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

std::string FormatBufferSetting(bool exists, uint32_t frames) {
    if (!exists || frames == NUDDC_PREF_BUF_AUTO) {
        return "auto (1024 / 2048 / 4096)";
    }
    if (frames == NUDDC_PREF_BUF_HARMONIC) {
        return "harmonic (3528 / 3072 / 7056)";
    }
    if (frames == NUDDC_PREF_BUF_HARMONIC_LONG) {
        return "harmonic-long (7056 / 6144)";
    }
    char buf[128]{};
    std::snprintf(buf, sizeof(buf), "%u frames (fixed override)%s",
                  frames,
                  IsValidPreferredBufferFrames(frames) ? "" : " [WARN: out of range or not a multiple of 8]");
    return buf;
}

const char* TelemetryModeToString(uint32_t mode) {
    switch (mode) {
        case NUDDC_TELEM_SILENT: return "0 (Silent)";
        case NUDDC_TELEM_FULL:   return "1 (Full)";
        default:                 return "unknown";
    }
}

std::string ClampedFlagsToString(uint32_t flags) {
    if (flags == 0U) {
        return "none";
    }
    std::string out;
    auto appendFlag = [&](uint32_t bit, const char* name) {
        if ((flags & bit) != 0U) {
            if (!out.empty()) out += "|";
            out += name;
        }
    };
    appendFlag(NUDDC_CLAMP_URB_MS, "UrbMs");
    appendFlag(NUDDC_CLAMP_QUEUE_COUNT, "QueueCount");
    appendFlag(NUDDC_CLAMP_IIR_SHIFT_K, "IirShiftK");
    appendFlag(NUDDC_CLAMP_CAPTURE_FRAMES, "CaptureFrames");
    appendFlag(NUDDC_CLAMP_START_MARGIN, "StartMargin");
    appendFlag(NUDDC_CLAMP_EP0_POLL_MS, "Ep0PollMs");
    appendFlag(NUDDC_CLAMP_FB_URB_MS, "FbUrbMs");
    appendFlag(NUDDC_CLAMP_WAVERT_BUFFER, "WaveRtBuffer");
    appendFlag(NUDDC_CLAMP_PREROLL_MS, "PrerollMs");
    appendFlag(NUDDC_CLAMP_PACING_MODE, "PACING");
    appendFlag(NUDDC_CLAMP_ZERO_COPY, "ZERO_COPY");
    const uint32_t knownMask =
        NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_QUEUE_COUNT | NUDDC_CLAMP_IIR_SHIFT_K |
        NUDDC_CLAMP_CAPTURE_FRAMES | NUDDC_CLAMP_START_MARGIN | NUDDC_CLAMP_EP0_POLL_MS |
        NUDDC_CLAMP_FB_URB_MS | NUDDC_CLAMP_WAVERT_BUFFER | NUDDC_CLAMP_PREROLL_MS |
        NUDDC_CLAMP_PACING_MODE | NUDDC_CLAMP_ZERO_COPY;
    if ((flags & ~knownMask) != 0U) {
        if (!out.empty()) out += "|";
        char hexBuf[16]{};
        std::snprintf(hexBuf, sizeof(hexBuf), "0x%x", flags & ~knownMask);
        out += hexBuf;
    }
    return out;
}

std::string ContiguousDmaFlagsToString(uint32_t flags) {
    if (flags == 0U) {
        return "none (NonPagedPool fallback)";
    }
    std::string out;
    auto appendFlag = [&](uint32_t bit, const char* name) {
        if ((flags & bit) != 0U) {
            if (!out.empty()) out += "|";
            out += name;
        }
    };
    appendFlag(NUDDC_DMA_FLAG_SHM_CONTIGUOUS, "ShmContig");
    appendFlag(NUDDC_DMA_FLAG_OUT_CONTIGUOUS, "OutDmaBufContig");
    appendFlag(NUDDC_DMA_FLAG_WASAPI_CONTIGUOUS, "WasapiBufContig");
    appendFlag(NUDDC_DMA_FLAG_SHM_BELOW_4GB, "Shm<4GB");
    appendFlag(NUDDC_DMA_FLAG_OUT_BELOW_4GB, "Out<4GB");
    appendFlag(NUDDC_DMA_FLAG_WASAPI_BELOW_4GB, "Wasapi<4GB");
    appendFlag(NUDDC_DMA_FLAG_FB_BELOW_4GB, "Fb<4GB");
    appendFlag(NUDDC_DMA_FLAG_WASAPI_NO_64K_SPLIT, "WasapiNo64kSplit");
    const uint32_t knownMask =
        NUDDC_DMA_FLAG_SHM_CONTIGUOUS |
        NUDDC_DMA_FLAG_OUT_CONTIGUOUS |
        NUDDC_DMA_FLAG_WASAPI_CONTIGUOUS |
        NUDDC_DMA_FLAG_SHM_BELOW_4GB |
        NUDDC_DMA_FLAG_OUT_BELOW_4GB |
        NUDDC_DMA_FLAG_WASAPI_BELOW_4GB |
        NUDDC_DMA_FLAG_FB_BELOW_4GB |
        NUDDC_DMA_FLAG_WASAPI_NO_64K_SPLIT;
    if ((flags & ~knownMask) != 0U) {
        if (!out.empty()) out += "|";
        char hexBuf[16]{};
        std::snprintf(hexBuf, sizeof(hexBuf), "0x%x", flags & ~knownMask);
        out += hexBuf;
    }
    return out;
}

std::string ExtFlagsToString(uint16_t extFlags) {
    const char* fbSparseStr = "OFF";
    if ((extFlags & NUDDC_EXT_REQ_FB_SPARSE_1PKT) != 0U) {
        if ((extFlags & NUDDC_EXT_STAT_FB_SPARSE_FALLBACK) != 0U) {
            fbSparseStr = "FALLBACK";
        } else if ((extFlags & NUDDC_EXT_STAT_FB_SPARSE_ACTIVE) != 0U) {
            fbSparseStr = "ON";
        } else {
            fbSparseStr = "ON(req)";
        }
    }

    const char* chainedMdlStr = "OFF";
    if ((extFlags & NUDDC_EXT_REQ_CHAINED_MDL) != 0U) {
        if ((extFlags & NUDDC_EXT_STAT_CHAINED_MDL_FALLBACK) != 0U) {
            chainedMdlStr = "FALLBACK";
        } else if ((extFlags & NUDDC_EXT_STAT_CHAINED_MDL_ACTIVE) != 0U) {
            chainedMdlStr = "ON";
        } else {
            chainedMdlStr = "ON(req)";
        }
    }

    const char* ppmCacheStr = "OFF";
    if ((extFlags & NUDDC_EXT_REQ_PPM_CACHE) != 0U) {
        ppmCacheStr = ((extFlags & NUDDC_EXT_STAT_PPM_CACHE_HIT) != 0U) ? "HIT" : "ON";
    }

    char buf[192]{};
    std::snprintf(buf, sizeof(buf),
                  "FbSparse=%s, ChainedMdl=%s, PpmCache=%s",
                  fbSparseStr, chainedMdlStr, ppmCacheStr);
    std::string out(buf);

    const uint32_t batchCode = NUDDC_EXT_GET_BATCH_CODE(extFlags);
    if (batchCode != NUDDC_ASIO_BATCH_1X) {
        out += ", Batch=";
        out += AsioBatchCodeToString(batchCode);
    }
    if ((extFlags & NUDDC_EXT_STAT_CRYSTAL_LOCKED) != 0U) {
        out += ", CrystalLock=LOCKED";
    }
    if ((extFlags & NUDDC_EXT_STAT_TYPE2_ACTIVE) != 0U) {
        out += ", Type2=ON";
    }
    if ((extFlags & NUDDC_EXT_STAT_TELEM_LEASE_ACTIVE) != 0U) {
        out += ", TelemLease=ON";
    }
    return out;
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

        auto applyExtBoolBit = [&](uint16_t bit,
                                   const char* altOff,
                                   const char* altOn,
                                   const char* errMsg) -> bool {
            if (EqI(val, "0") || EqI(val, "off") || (altOff != nullptr && EqI(val, altOff))) {
                working.ExtFlags = static_cast<uint16_t>(working.ExtFlags & ~bit);
            } else if (EqI(val, "1") || EqI(val, "on") || (altOn != nullptr && EqI(val, altOn))) {
                working.ExtFlags = static_cast<uint16_t>(working.ExtFlags | bit);
            } else {
                outError = errMsg;
                return false;
            }
            modified = true;
            return true;
        };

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
        } else if (std::strcmp(opt, "--zerocopy") == 0) {
            if (!needVal(val)) return false;
            if (EqI(val, "0") || EqI(val, "off") || EqI(val, "copy")) {
                working.ZeroCopyMode = 0U;
            } else if (EqI(val, "1") || EqI(val, "on") || EqI(val, "zerocopy")) {
                working.ZeroCopyMode = 1U;
            } else {
                outError = "--zerocopy must be 0 or 1.";
                return false;
            }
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
        } else if (std::strcmp(opt, "--fb-align") == 0) {
            if (!needVal(val)) return false;
            if (EqI(val, "0") || EqI(val, "off") || EqI(val, "asap")) {
                working.FbPhaseAlign = 0U;
            } else if (EqI(val, "1") || EqI(val, "on") || EqI(val, "explicit")) {
                working.FbPhaseAlign = 1U;
            } else {
                outError = "--fb-align must be 0 or 1.";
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
        } else if (std::strcmp(opt, "--fb-sparse") == 0) {
            if (!needVal(val)) return false;
            if (!applyExtBoolBit(NUDDC_EXT_REQ_FB_SPARSE_1PKT, "contiguous", "sparse",
                                 "--fb-sparse must be 0 or 1.")) {
                return false;
            }
        } else if (std::strcmp(opt, "--chained-mdl") == 0) {
            if (!needVal(val)) return false;
            if (!applyExtBoolBit(NUDDC_EXT_REQ_CHAINED_MDL, nullptr, nullptr,
                                 "--chained-mdl must be 0 or 1.")) {
                return false;
            }
        } else if (std::strcmp(opt, "--ppm-cache") == 0) {
            if (!needVal(val)) return false;
            if (!applyExtBoolBit(NUDDC_EXT_REQ_PPM_CACHE, nullptr, nullptr,
                                 "--ppm-cache must be 0 or 1.")) {
                return false;
            }
        } else if (std::strcmp(opt, "--preroll") == 0) {
            if (!needVal(val)) return false;
            if (EqI(val, "off")) {
                num = 0U;
            } else if (!ParseUint32Strict(val, num) || num > NUDDC_MAX_PREROLL_MS) {
                char msg[64]{};
                std::snprintf(msg, sizeof(msg), "--preroll must be 0..%u (ms).",
                              static_cast<unsigned>(NUDDC_MAX_PREROLL_MS));
                outError = msg;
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
                char msg[64]{};
                std::snprintf(msg, sizeof(msg), "--k must be 0..%u.",
                              static_cast<unsigned>(NUDDC_MAX_IIR_SHIFT_K));
                outError = msg;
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
                char msg[96]{};
                std::snprintf(msg, sizeof(msg),
                              "--asio-cpu must be 0..%u, 'auto', 'default', or 'keep'.", maxCpu);
                outError = msg;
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
        } else if (std::strcmp(opt, "--telem") == 0) {
            if (!needVal(val)) return false;
            if (EqI(val, "0") || EqI(val, "silent") || EqI(val, "off")) {
                working.TelemetryMode = NUDDC_TELEM_SILENT;
            } else if (EqI(val, "1") || EqI(val, "full") || EqI(val, "on")) {
                working.TelemetryMode = NUDDC_TELEM_FULL;
            } else {
                outError = "--telem must be 0 or 1.";
                return false;
            }
            modified = true;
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

std::string SupportedRatesToString(uint32_t mask) {
    static const struct {
        uint32_t bit;
        const char* label;
    } kRates[] = {
        {0, "44.1k"}, {1, "48k"},   {2, "88.2k"},  {3, "96k"},
        {4, "176.4k"}, {5, "192k"}, {6, "352.8k"}, {7, "384k"},
        {8, "705.6k"}, {9, "768k"}
    };
    std::string out;
    for (const auto& r : kRates) {
        if ((mask & (1U << r.bit)) != 0U) {
            if (!out.empty()) out += ", ";
            out += r.label;
        }
    }
    return out.empty() ? "(none)" : out;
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

std::string FormatPpmTag(double samplesPerUframe, uint32_t sampleRateHz) {
    if (sampleRateHz == 0U || samplesPerUframe <= 0.0) {
        return "(N/A)";
    }
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "(%.1f ppm)", PpmFromNominal(samplesPerUframe, sampleRateHz));
    return buf;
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
    char buf[512]{};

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

    if (!leaseProbeOk && hasAsioInfo) {
        res.status = KernelIoctlProbeStatus::LeaseProbeErrorOnly;
        res.ok = false;
        std::snprintf(buf, sizeof(buf),
                      "Kernel IOCTLs: IOCTL 0x808 active, but IOCTL 0x807 probe returned error %lu (%s).",
                      static_cast<unsigned long>(leaseProbeWinErr),
                      leaseProbeErr.empty() ? "unknown" : leaseProbeErr.c_str());
        res.message = buf;
        return res;
    }

    res.status = KernelIoctlProbeStatus::BothFailed;
    res.ok = false;
    std::snprintf(buf, sizeof(buf),
                  "Kernel IOCTLs: IOCTL 0x807 probe failed (err=%lu: %s) and IOCTL 0x808 failed (err=%lu: %s).",
                  static_cast<unsigned long>(leaseProbeWinErr),
                  leaseProbeErr.empty() ? "unknown" : leaseProbeErr.c_str(),
                  static_cast<unsigned long>(asioInfoWinErr),
                  asioInfoErr.empty() ? "unknown" : asioInfoErr.c_str());
    res.message = buf;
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

    const std::string clampStr = ClampedFlagsToString(flags);
    auto formatClampMsg = [&](const char* label) -> std::string {
        char buf[384]{};
        std::snprintf(buf, sizeof(buf),
                      "%s (%s): UrbMs %u->%u, Queue %u->%u, FbUrb %u->%u, IirK %u->%u, Preroll=%ums.",
                      label,
                      clampStr.c_str(),
                      tuning.UrbMs, tuning.EffectiveUrbMs,
                      tuning.UrbQueueCount, tuning.EffectiveQueueCount,
                      tuning.FbUrbMs, tuning.EffectiveFbUrbMs,
                      tuning.FeedbackIirShiftK, tuning.EffectiveIirShiftK,
                      static_cast<unsigned>(tuning.RateChangePrerollMs));
        return buf;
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
          (flags & (NUDDC_CLAMP_URB_MS | NUDDC_CLAMP_QUEUE_COUNT)) == 0U) &&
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
        NUDDC_CLAMP_FB_URB_MS | NUDDC_CLAMP_PACING_MODE | NUDDC_CLAMP_ZERO_COPY;
    if (sampleRateHz >= 352800U && (flags & ~highRateAllowedMask) == 0U) {
        bool allValid = true;
        if ((flags & NUDDC_CLAMP_URB_MS) != 0U) {
            if (sampleRateHz >= 705600U) {
                allValid = allValid && (tuning.UrbMs > 1U && tuning.EffectiveUrbMs == 1U);
            } else {
                const bool ok8 = (tuning.EffectiveUrbMs == 8U && tuning.UrbMs > 8U);
                const bool ok4 = (tuning.EffectiveUrbMs == 4U && tuning.UrbMs > 4U);
                allValid = allValid && (ok8 || ok4);
            }
        }
        if ((flags & NUDDC_CLAMP_QUEUE_COUNT) != 0U) {
            const uint32_t expectedMaxQ =
                (sampleRateHz < 705600U && tuning.EffectiveUrbMs == 8U) ? 3U : 4U;
            allValid = allValid &&
                       (tuning.UrbQueueCount > expectedMaxQ &&
                        tuning.EffectiveQueueCount == expectedMaxQ);
        }
        if ((flags & NUDDC_CLAMP_IIR_SHIFT_K) != 0U) {
            allValid = allValid && isValidHighRateIirClamp();
        }
        if ((flags & NUDDC_CLAMP_FB_URB_MS) != 0U) {
            const bool ultraFbClamp =
                (sampleRateHz >= 705600U && tuning.FbUrbMs > 4U && tuning.EffectiveFbUrbMs == 4U);
            const bool sparseFbClamp = (sparseFbActive && tuning.EffectiveFbUrbMs == 16U);
            allValid = allValid && (ultraFbClamp || sparseFbClamp);
        }
        if ((flags & NUDDC_CLAMP_PACING_MODE) != 0U) {
            allValid = allValid &&
                       (tuning.PacingMode == NUDDC_PACING_INFRA_BLK16 &&
                        tuning.EffectiveUrbMs < 16U);
        }
        if (allValid) {
            res.status  = TuningClampsDiagStatus::ExpectedHighRateClamp;
            res.isInfo  = true;
            res.message = formatClampMsg("High-rate safety auto-clamp active");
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
        char buf[160]{};
        std::snprintf(buf, sizeof(buf),
                      "WATERFALL NU-DDC custom driver device index %u not found "
                      "(verify device count and nuddc_drv.sys binding).",
                      deviceIndex);
        return buf;
    }
    if (!foundPresentUsbDevice) {
        return "WATERFALL NU-DDC (USB\\VID_20B1&PID_3066) is not connected. "
               "Check USB cable/power and verify nuddc_drv.sys is bound.";
    }

    const std::string svc = serviceName.empty() ? std::string("none") : serviceName;
    char msg[320]{};
    if (StartsWithI(svc.c_str(), "xmosusbaudio") ||
        StartsWithI(svc.c_str(), "tusbaudio")) {
        std::snprintf(msg, sizeof(msg),
                      "WATERFALL NU-DDC (VID_20B1&PID_3066) is connected, but currently bound to "
                      "a vendor/OEM USB Audio driver (Service=%s). "
                      "Switch to nuddc_drv.sys (Direct or Hybrid) first.",
                      svc.c_str());
        return msg;
    }
    if (EqI(svc.c_str(), "usbaudio2") ||
        EqI(svc.c_str(), "usbaudio") ||
        EqI(svc.c_str(), "usbccgp")) {
        std::snprintf(msg, sizeof(msg),
                      "WATERFALL NU-DDC (VID_20B1&PID_3066) is connected, but currently bound to "
                      "Windows inbox driver (Service=%s). Switch to nuddc_drv.sys first.",
                      svc.c_str());
        return msg;
    }
    if (EqI(svc.c_str(), "nuddc_drv")) {
        return "WATERFALL NU-DDC is bound to nuddc_drv.sys, but GUID_DEVINTERFACE_NUDDC is "
               "not active (device may be stopped, disabled, or failed to start in Device Manager).";
    }
    std::snprintf(msg, sizeof(msg),
                  "WATERFALL NU-DDC (VID_20B1&PID_3066) is connected with Service=%s "
                  "(not nuddc_drv.sys). Verify driver binding.",
                  svc.c_str());
    return msg;
}

bool EnumeratePresentUsbDeviceIdsW(std::vector<wchar_t>& outMultiSz, ULONG& outChars) {
    outMultiSz.clear();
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
            outMultiSz.assign(2U, L'\0');
            outChars = 1UL;
            return true;
        }

        std::vector<wchar_t> buf(static_cast<size_t>(listChars) + 2U, L'\0');
        cr = CM_Get_Device_ID_ListW(
            L"USB",
            buf.data(),
            listChars,
            CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT);
        if (cr == CR_SUCCESS) {
            buf[static_cast<size_t>(listChars)] = L'\0';
            buf[static_cast<size_t>(listChars) + 1U] = L'\0';
            outMultiSz = std::move(buf);
            outChars = listChars;
            return true;
        }
        if (cr != CR_BUFFER_SMALL) {
            return false;
        }
    }
    return false;
}

}  // namespace nuddc
