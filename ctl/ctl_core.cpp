/* SPDX-License-Identifier: GPL-3.0-only */
#include <windows.h>
#include <setupapi.h>
#include <winioctl.h>

#include "ctl_core.h"

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

std::string WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()),
        nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string result(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()),
        result.data(), needed, nullptr, nullptr);
    return result;
}

bool EqI(const char* a, const char* b) noexcept {
    return _stricmp(a, b) == 0;
}

bool StartsWithI(const char* s, const char* prefix) noexcept {
    return _strnicmp(s, prefix, std::strlen(prefix)) == 0;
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

bool ParseUint32Strict(const std::string& text, uint32_t& outVal) {
    if (text.empty() || !std::isdigit(static_cast<unsigned char>(text[0]))) {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    unsigned long long parsed = std::strtoull(text.c_str(), &end, 10);
    if (errno == ERANGE || end == text.c_str() || *end != '\0' || parsed > 0xFFFFFFFFULL) {
        return false;
    }
    outVal = static_cast<uint32_t>(parsed);
    return true;
}

/* Read-only probe to distinguish unplugged vs vendor/OEM driver vs Windows inbox vs stopped driver. */
std::string DiagnoseMissingInterface(uint32_t deviceIndex) {
    if (deviceIndex > 0U) {
        char buf[160]{};
        std::snprintf(buf, sizeof(buf),
                      "WATERFALL NU-DDC custom driver device index %u not found "
                      "(verify device count and nuddc_drv.sys binding).",
                      deviceIndex);
        return buf;
    }

    HDEVINFO usbInfo = SetupDiGetClassDevsW(
        nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (usbInfo != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA devData{};
        devData.cbSize = sizeof(devData);
        for (DWORD idx = 0U; SetupDiEnumDeviceInfo(usbInfo, idx, &devData) != FALSE; ++idx) {
            wchar_t instanceId[256] = {};
            if (SetupDiGetDeviceInstanceIdW(
                    usbInfo, &devData, instanceId,
                    static_cast<DWORD>(_countof(instanceId) - 1U), nullptr) == FALSE) {
                continue;
            }
            if (!ContainsAsciiCaseInsensitive(instanceId, L"VID_20B1&PID_3066")) {
                continue;
            }
            if (ContainsAsciiCaseInsensitive(instanceId, L"&MI_")) {
                continue;
            }

            wchar_t svcBuf[128] = {};
            DWORD regType = 0;
            std::string serviceName = "none";
            if (SetupDiGetDeviceRegistryPropertyW(
                    usbInfo, &devData, SPDRP_SERVICE, &regType,
                    reinterpret_cast<PBYTE>(svcBuf),
                    static_cast<DWORD>(sizeof(svcBuf) - sizeof(wchar_t)), nullptr) != FALSE &&
                svcBuf[0] != L'\0') {
                serviceName = WideToUtf8(svcBuf);
            }
            SetupDiDestroyDeviceInfoList(usbInfo);

            char msg[320]{};
            if (StartsWithI(serviceName.c_str(), "xmosusbaudio") ||
                StartsWithI(serviceName.c_str(), "tusbaudio")) {
                std::snprintf(msg, sizeof(msg),
                              "WATERFALL NU-DDC (VID_20B1&PID_3066) is connected, but currently bound to "
                              "a vendor/OEM USB Audio driver (Service=%s). "
                              "Switch to nuddc_drv.sys (Direct or Hybrid) first.",
                              serviceName.c_str());
                return msg;
            }
            if (EqI(serviceName.c_str(), "usbaudio2") ||
                EqI(serviceName.c_str(), "usbaudio") ||
                EqI(serviceName.c_str(), "usbccgp")) {
                std::snprintf(msg, sizeof(msg),
                              "WATERFALL NU-DDC (VID_20B1&PID_3066) is connected, but currently bound to "
                              "Windows inbox driver (Service=%s). Switch to nuddc_drv.sys first.",
                              serviceName.c_str());
                return msg;
            }
            if (EqI(serviceName.c_str(), "nuddc_drv")) {
                return "WATERFALL NU-DDC is bound to nuddc_drv.sys, but GUID_DEVINTERFACE_NUDDC is "
                       "not active (device may be stopped, disabled, or failed to start in Device Manager).";
            }
            std::snprintf(msg, sizeof(msg),
                          "WATERFALL NU-DDC (VID_20B1&PID_3066) is connected with Service=%s "
                          "(not nuddc_drv.sys). Verify driver binding.",
                          serviceName.c_str());
            return msg;
        }
        SetupDiDestroyDeviceInfoList(usbInfo);
    }

    return "WATERFALL NU-DDC (USB\\VID_20B1&PID_3066) is not connected. "
           "Check USB cable/power and verify nuddc_drv.sys is bound.";
}

}  // namespace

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

    HDEVINFO devInfo = SetupDiGetClassDevsW(
        &kNuddcDevInterfaceGuid,
        nullptr,
        nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devInfo == INVALID_HANDLE_VALUE) {
        lastWin32Error_ = GetLastError();
        outError = "SetupDiGetClassDevsW failed: " + FormatWin32Error(lastWin32Error_);
        return false;
    }

    SP_DEVICE_INTERFACE_DATA ifData{};
    ifData.cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);
    if (!SetupDiEnumDeviceInterfaces(
            devInfo, nullptr, &kNuddcDevInterfaceGuid, deviceIndex, &ifData)) {
        const DWORD err = GetLastError();
        lastWin32Error_ = err;
        SetupDiDestroyDeviceInfoList(devInfo);
        if (err == ERROR_NO_MORE_ITEMS) {
            outError = DiagnoseMissingInterface(deviceIndex);
        } else {
            outError = "SetupDiEnumDeviceInterfaces failed: " + FormatWin32Error(err);
        }
        return false;
    }

    DWORD requiredSize = 0;
    SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, nullptr, 0, &requiredSize, nullptr);
    const DWORD sizeErr = GetLastError();
    if (requiredSize < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) ||
        sizeErr != ERROR_INSUFFICIENT_BUFFER) {
        lastWin32Error_ = sizeErr;
        SetupDiDestroyDeviceInfoList(devInfo);
        outError = "SetupDiGetDeviceInterfaceDetailW(size) failed: " + FormatWin32Error(sizeErr);
        return false;
    }

    std::vector<uint8_t> detailBuf(static_cast<size_t>(requiredSize) + sizeof(wchar_t), 0);
    auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detailBuf.data());
    detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

    if (!SetupDiGetDeviceInterfaceDetailW(
            devInfo, &ifData, detail, requiredSize, nullptr, nullptr)) {
        const DWORD err = GetLastError();
        lastWin32Error_ = err;
        SetupDiDestroyDeviceInfoList(devInfo);
        outError = "SetupDiGetDeviceInterfaceDetailW failed: " + FormatWin32Error(err);
        return false;
    }

    const std::wstring wPath(detail->DevicePath);
    SetupDiDestroyDeviceInfoList(devInfo);

    const DWORD access = writeAccess ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;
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

bool NuddcClient::GetCaps(NUDDC_CAPS_OUT& outCaps, std::string& outError) const {
    lastWin32Error_ = ERROR_SUCCESS;
    if (!IsOpen()) {
        lastWin32Error_ = ERROR_INVALID_HANDLE;
        outError = "Device handle is not open.";
        return false;
    }
    NUDDC_CAPS_OUT caps{};
    DWORD bytesReturned = 0;
    if (!DeviceIoControl(
            handle_,
            IOCTL_NUDDC_GET_CAPS,
            nullptr, 0,
            &caps, static_cast<DWORD>(sizeof(caps)),
            &bytesReturned,
            nullptr)) {
        lastWin32Error_ = GetLastError();
        outError = "IOCTL_NUDDC_GET_CAPS failed: " + FormatWin32Error(lastWin32Error_);
        if (IsDeviceDisconnectError(lastWin32Error_)) {
            outError += " [device disconnected or reset]";
        }
        return false;
    }
    if (bytesReturned != sizeof(caps)) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf),
                      "IOCTL_NUDDC_GET_CAPS returned unexpected size %lu (expected %zu).",
                      static_cast<unsigned long>(bytesReturned), sizeof(caps));
        outError = buf;
        return false;
    }
    outCaps = caps;
    return true;
}

bool NuddcClient::GetStats(bool resetInterval, NUDDC_STATS_OUT& outStats, std::string& outError) const {
    lastWin32Error_ = ERROR_SUCCESS;
    if (!IsOpen()) {
        lastWin32Error_ = ERROR_INVALID_HANDLE;
        outError = "Device handle is not open.";
        return false;
    }
    NUDDC_STATS_IN in{};
    in.Flags = resetInterval ? NUDDC_STATS_FLAG_RESET : 0U;
    NUDDC_STATS_OUT stats{};
    DWORD bytesReturned = 0;
    if (!DeviceIoControl(
            handle_,
            IOCTL_NUDDC_GET_STATS,
            &in, static_cast<DWORD>(sizeof(in)),
            &stats, static_cast<DWORD>(sizeof(stats)),
            &bytesReturned,
            nullptr)) {
        lastWin32Error_ = GetLastError();
        outError = "IOCTL_NUDDC_GET_STATS failed: " + FormatWin32Error(lastWin32Error_);
        if (IsDeviceDisconnectError(lastWin32Error_)) {
            outError += " [device disconnected or reset]";
        }
        return false;
    }
    if (bytesReturned != sizeof(stats)) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf),
                      "IOCTL_NUDDC_GET_STATS returned unexpected size %lu (expected %zu).",
                      static_cast<unsigned long>(bytesReturned), sizeof(stats));
        outError = buf;
        return false;
    }
    outStats = stats;
    return true;
}

bool NuddcClient::SetTuningLive(const NUDDC_TUNING_PARAMS& requested,
                                NUDDC_TUNING_PARAMS& outEffective,
                                std::string& outError) const {
    lastWin32Error_ = ERROR_SUCCESS;
    if (!IsOpen()) {
        lastWin32Error_ = ERROR_INVALID_HANDLE;
        outError = "Device handle is not open.";
        return false;
    }
    NUDDC_TUNING_PARAMS inParams = requested;
    NUDDC_TUNING_PARAMS outParams{};
    DWORD bytesReturned = 0;
    if (!DeviceIoControl(
            handle_,
            IOCTL_NUDDC_SET_TUNING_LIVE,
            &inParams, static_cast<DWORD>(sizeof(inParams)),
            &outParams, static_cast<DWORD>(sizeof(outParams)),
            &bytesReturned,
            nullptr)) {
        lastWin32Error_ = GetLastError();
        outError = "IOCTL_NUDDC_SET_TUNING_LIVE failed: " + FormatWin32Error(lastWin32Error_);
        if (IsDeviceDisconnectError(lastWin32Error_)) {
            outError += " [device disconnected or reset]";
        }
        return false;
    }
    if (bytesReturned != sizeof(outParams)) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf),
                      "IOCTL_NUDDC_SET_TUNING_LIVE returned unexpected size %lu (expected %zu).",
                      static_cast<unsigned long>(bytesReturned), sizeof(outParams));
        outError = buf;
        return false;
    }
    outEffective = outParams;
    return true;
}

bool NuddcClient::SetTelemetryLease(bool enable, std::string& outError) const {
    lastWin32Error_ = ERROR_SUCCESS;
    if (!IsOpen()) {
        lastWin32Error_ = ERROR_INVALID_HANDLE;
        outError = "Device handle is not open.";
        return false;
    }
    NUDDC_TELEMETRY_LEASE_IN inReq{};
    inReq.Enable = enable ? 1U : 0U;
    DWORD bytesReturned = 0;
    if (!DeviceIoControl(
            handle_,
            IOCTL_NUDDC_SET_TELEMETRY_LEASE,
            &inReq, static_cast<DWORD>(sizeof(inReq)),
            nullptr, 0,
            &bytesReturned,
            nullptr)) {
        lastWin32Error_ = GetLastError();
        outError = "IOCTL_NUDDC_SET_TELEMETRY_LEASE failed: " + FormatWin32Error(lastWin32Error_);
        if (IsDeviceDisconnectError(lastWin32Error_)) {
            outError += " [device disconnected or reset]";
        }
        return false;
    }
    return true;
}

bool NuddcClient::GetAsioInfo(NUDDC_ASIO_INFO_OUT& outInfo, std::string& outError) const {
    lastWin32Error_ = ERROR_SUCCESS;
    if (!IsOpen()) {
        lastWin32Error_ = ERROR_INVALID_HANDLE;
        outError = "Device handle is not open.";
        return false;
    }
    NUDDC_ASIO_INFO_OUT info{};
    DWORD bytesReturned = 0;
    if (!DeviceIoControl(
            handle_,
            IOCTL_NUDDC_GET_ASIO_INFO,
            nullptr, 0,
            &info, static_cast<DWORD>(sizeof(info)),
            &bytesReturned,
            nullptr)) {
        lastWin32Error_ = GetLastError();
        outError = "IOCTL_NUDDC_GET_ASIO_INFO failed: " + FormatWin32Error(lastWin32Error_);
        if (IsDeviceDisconnectError(lastWin32Error_)) {
            outError += " [device disconnected or reset]";
        }
        return false;
    }
    if (bytesReturned != sizeof(info)) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf),
                      "IOCTL_NUDDC_GET_ASIO_INFO returned unexpected size %lu (expected %zu).",
                      static_cast<unsigned long>(bytesReturned), sizeof(info));
        outError = buf;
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
    const uint32_t effBatch       = (batchMult >= 1U && batchMult <= 8U) ? batchMult : 1U;
    const uint32_t liveBatch      = (effBatch < 8U) ? 8U : effBatch;
    const uint32_t maxUrbMs       = (sampleRateHz >= 705600U) ? 1U : (sampleRateHz >= 352800U) ? 4U : 16U;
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
    const uint32_t batchCode = NUDDC_EXT_GET_BATCH_CODE(tuning.ExtFlags);
    const uint32_t reqMult   = NUDDC_ASIO_BATCH_CODE_TO_MULT(batchCode);
    if (reqMult <= 1U) {
        return "1x";
    }

    if (sampleRateHz > 0U) {
        uint32_t urbMs = tuning.EffectiveUrbMs;
        if (urbMs < NUDDC_MIN_URB_MS || urbMs > NUDDC_MAX_URB_MS) {
            urbMs = (tuning.UrbMs >= NUDDC_MIN_URB_MS && tuning.UrbMs <= NUDDC_MAX_URB_MS)
                ? tuning.UrbMs
                : ((sampleRateHz >= 352800U) ? 4U : 16U);
        }
        uint32_t queueCount = tuning.EffectiveQueueCount;
        if (queueCount < NUDDC_MIN_QUEUE_COUNT || queueCount > NUDDC_MAX_QUEUE_COUNT) {
            queueCount = (tuning.UrbQueueCount >= NUDDC_MIN_QUEUE_COUNT &&
                          tuning.UrbQueueCount <= NUDDC_MAX_QUEUE_COUNT)
                ? tuning.UrbQueueCount
                : 3U;
        }
        const uint32_t bufFrames = ResolvePreferredBufferFramesForRate(
            hasPrefBuf ? prefBufFrames : NUDDC_PREF_BUF_AUTO, sampleRateHz);
        const bool compactRing =
            (tuning.ZeroCopyMode != 0U) &&
            ((tuning.ExtFlags & NUDDC_EXT_REQ_CHAINED_MDL) != 0U) &&
            ((tuning.ExtFlags & NUDDC_EXT_STAT_CHAINED_MDL_FALLBACK) == 0U);
        const uint32_t ringCap = compactRing
            ? ComputeCompactAsioRingCapForCtl(sampleRateHz, bufFrames, reqMult)
            : NUDDC_RING_CAPACITY_FRAMES;
        const uint32_t effMult = ComputeEffectiveAsioBatchMultiplier(
            bufFrames, urbMs, sampleRateHz, ringCap, queueCount, reqMult);
        if (effMult < reqMult) {
            char buf[128]{};
            std::snprintf(buf, sizeof(buf),
                          "%ux -> eff %ux (ring headroom snap; playback-only, DAW not recommended)",
                          reqMult, effMult);
            return buf;
        }
    }

    char buf[96]{};
    std::snprintf(buf, sizeof(buf), "%ux (playback-only; DAW not recommended)", reqMult);
    return buf;
}

std::string FormatAsioBatchSummaryLive(const NUDDC_TUNING_PARAMS& tuning,
                                       uint32_t sampleRateHz,
                                       uint32_t activeBufFrames,
                                       uint32_t activeRingCap) {
    const uint32_t batchCode = NUDDC_EXT_GET_BATCH_CODE(tuning.ExtFlags);
    const uint32_t reqMult   = NUDDC_ASIO_BATCH_CODE_TO_MULT(batchCode);
    if (reqMult <= 1U) {
        return "1x";
    }
    if (sampleRateHz > 0U && activeBufFrames > 0U && activeRingCap > 0U) {
        uint32_t urbMs = tuning.EffectiveUrbMs;
        if (urbMs < NUDDC_MIN_URB_MS || urbMs > NUDDC_MAX_URB_MS) {
            urbMs = (tuning.UrbMs >= NUDDC_MIN_URB_MS && tuning.UrbMs <= NUDDC_MAX_URB_MS)
                ? tuning.UrbMs
                : ((sampleRateHz >= 352800U) ? 4U : 16U);
        }
        uint32_t queueCount = tuning.EffectiveQueueCount;
        if (queueCount < NUDDC_MIN_QUEUE_COUNT || queueCount > NUDDC_MAX_QUEUE_COUNT) {
            queueCount = (tuning.UrbQueueCount >= NUDDC_MIN_QUEUE_COUNT &&
                          tuning.UrbQueueCount <= NUDDC_MAX_QUEUE_COUNT)
                ? tuning.UrbQueueCount
                : 3U;
        }
        const uint32_t effMult = ComputeEffectiveAsioBatchMultiplier(
            activeBufFrames, urbMs, sampleRateHz, activeRingCap, queueCount, reqMult);
        if (effMult < reqMult) {
            char buf[128]{};
            std::snprintf(buf, sizeof(buf),
                          "%ux -> eff %ux (live ring headroom; playback-only, DAW not recommended)",
                          reqMult, effMult);
            return buf;
        }
    }
    char buf[96]{};
    std::snprintf(buf, sizeof(buf), "%ux (playback-only; DAW not recommended)", reqMult);
    return buf;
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
            uint16_t reqBits = static_cast<uint16_t>(working.ExtFlags & NUDDC_EXT_REQ_MASK);
            if (EqI(val, "0") || EqI(val, "off") || EqI(val, "contiguous")) {
                reqBits = static_cast<uint16_t>(reqBits & ~NUDDC_EXT_REQ_FB_SPARSE_1PKT);
            } else if (EqI(val, "1") || EqI(val, "on") || EqI(val, "sparse")) {
                reqBits = static_cast<uint16_t>(reqBits | NUDDC_EXT_REQ_FB_SPARSE_1PKT);
            } else {
                outError = "--fb-sparse must be 0 or 1.";
                return false;
            }
            working.ExtFlags = reqBits;
            modified = true;
        } else if (std::strcmp(opt, "--chained-mdl") == 0) {
            if (!needVal(val)) return false;
            uint16_t reqBits = static_cast<uint16_t>(working.ExtFlags & NUDDC_EXT_REQ_MASK);
            if (EqI(val, "0") || EqI(val, "off")) {
                reqBits = static_cast<uint16_t>(reqBits & ~NUDDC_EXT_REQ_CHAINED_MDL);
            } else if (EqI(val, "1") || EqI(val, "on")) {
                reqBits = static_cast<uint16_t>(reqBits | NUDDC_EXT_REQ_CHAINED_MDL);
            } else {
                outError = "--chained-mdl must be 0 or 1.";
                return false;
            }
            working.ExtFlags = reqBits;
            modified = true;
        } else if (std::strcmp(opt, "--ppm-cache") == 0) {
            if (!needVal(val)) return false;
            uint16_t reqBits = static_cast<uint16_t>(working.ExtFlags & NUDDC_EXT_REQ_MASK);
            if (EqI(val, "0") || EqI(val, "off")) {
                reqBits = static_cast<uint16_t>(reqBits & ~NUDDC_EXT_REQ_PPM_CACHE);
            } else if (EqI(val, "1") || EqI(val, "on")) {
                reqBits = static_cast<uint16_t>(reqBits | NUDDC_EXT_REQ_PPM_CACHE);
            } else {
                outError = "--ppm-cache must be 0 or 1.";
                return false;
            }
            working.ExtFlags = reqBits;
            modified = true;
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
            working.ExtFlags = static_cast<uint16_t>(
                (working.ExtFlags & NUDDC_EXT_REQ_MASK) | NUDDC_EXT_REQ_PREROLL_EXPLICIT);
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
            const uint16_t reqBits = static_cast<uint16_t>(working.ExtFlags & NUDDC_EXT_REQ_MASK);
            working.ExtFlags = NUDDC_EXT_SET_BATCH_CODE(reqBits, batchCode);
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

std::string FormatPpmTag(double samplesPerUframe, uint32_t sampleRateHz) {
    if (sampleRateHz == 0U || samplesPerUframe <= 0.0) {
        return "(N/A)";
    }
    const double nominal = static_cast<double>(sampleRateHz) / 8000.0;
    const double ppm = ((samplesPerUframe - nominal) / nominal) * 1.0e6;
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "(%.1f ppm)", ppm);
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
    if (EqI(s, "v334-like") || EqI(s, "v334") || EqI(s, "compat") || EqI(s, "reference")) {
        outPreset = TuningPreset::V334Like;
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
                           "'. Expected: ultra-quiet|balanced|low-latency|compat|v334-like.";
                return false;
            }
            hasPreset = true;
        } else {
            outError = std::string("Unexpected extra argument: ") + arg;
            return false;
        }
    }

    if (!hasPreset) {
        outError = "Usage: nuddc-ctl preset <ultra-quiet|balanced|low-latency|compat|v334-like> [--save-buffer] [--keep-telemetry]";
        return false;
    }
    return true;
}

const char* TuningPresetToString(TuningPreset preset) {
    switch (preset) {
        case TuningPreset::UltraQuiet: return "ultra-quiet";
        case TuningPreset::Balanced:   return "balanced";
        case TuningPreset::LowLatency: return "low-latency";
        case TuningPreset::V334Like:   return "v334-like";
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

        case TuningPreset::V334Like:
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
        case TuningPreset::V334Like:   return 1024U;
    }
    return 0U;
}

const char* PresetRecommendedBufferLabel(TuningPreset preset) {
    switch (preset) {
        case TuningPreset::UltraQuiet: return "auto (1024 @ <=48kHz, 2048 @ 88.2/96kHz, 4096 @ >=176.4kHz)";
        case TuningPreset::Balanced:   return "auto (1024 @ <=48kHz, 2048 @ 88.2/96kHz, 4096 @ >=176.4kHz)";
        case TuningPreset::LowLatency: return "256 frames";
        case TuningPreset::V334Like:   return "1024 frames (compatibility / reference preset)";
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

bool IsV334LikePresetTuning(const NUDDC_TUNING_PARAMS& tuning) noexcept {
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

    if (IsV334LikePresetTuning(tuning)) {
        res.status = TelemetryModeDiagStatus::IntentionalV334Preset;
        res.isInfo = true;
        res.message = "TelemetryMode=1 (Full) is active as part of the compatibility ('v334-like') preset. "
                      "Switch to 'ultra-quiet' or run 'nuddc-ctl tune --telem 0' to restore silent mode.";
        return res;
    }

    res.status = TelemetryModeDiagStatus::UnexpectedLatchedFull;
    res.isWarn = true;
    res.message = "TelemetryMode=1 (Full) is permanently latched ON without a TelemetryLease! "
                  "Run 'nuddc-ctl tune --telem 0' to restore silent mode.";
    return res;
}

}  // namespace nuddc
