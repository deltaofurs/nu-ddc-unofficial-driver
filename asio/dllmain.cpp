// SPDX-License-Identifier: GPL-3.0-only
// WATERFALL NU-DDC Minimal ASIO 2.2 Driver
// COM DLL entry point and self-registration (64-bit native & 32-bit WoW64).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <olectl.h>

#include "class_factory.h"
#include "nuddc_abi.h"

#include <atomic>
#include <cstdlib>
#include <cwchar>
#include <new>

namespace nuddc::asio {

#if defined(_MSC_VER) && !defined(_DEBUG)
#pragma optimize("t", off)
#pragma optimize("s", on)
#endif

namespace {

std::atomic<LONG> g_dllRefCount{0};
HMODULE           g_hModule = nullptr;

// Compile-time constant registry paths (zero heap allocations, zero std::wstring / MSVCP140).
constexpr wchar_t kClsidRegSubKey[]       = L"SOFTWARE\\Classes\\CLSID\\" NUDDC_ASIO_CLSID_STR;
constexpr wchar_t kInprocServer32SubKey[] = L"SOFTWARE\\Classes\\CLSID\\" NUDDC_ASIO_CLSID_STR L"\\InprocServer32";
constexpr wchar_t kAsioRegSubKey[]        = L"SOFTWARE\\ASIO\\NU-DDC Unofficial Minimal";

constexpr bool WideStrEqual(const wchar_t* a, const wchar_t* b) noexcept
{
    while (*a != L'\0' && *b != L'\0') {
        if (*a != *b) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == *b;
}

static_assert(WideStrEqual(kAsioClsidString, NUDDC_ASIO_CLSID_STR),
              "ASIO CLSID string mismatch with nuddc_abi.h");
static_assert(WideStrEqual(kAsioRegSubKey + 14, kAsioRegDriverNameW),
              "kAsioRegSubKey must match kAsioRegDriverNameW");

LONG SetRegStringValue(HKEY hKey, const wchar_t* valueName, const wchar_t* data) noexcept
{
    const DWORD byteSize = static_cast<DWORD>((std::wcslen(data) + 1U) * sizeof(wchar_t));
    return RegSetValueExW(hKey,
                          valueName,
                          0,
                          REG_SZ,
                          reinterpret_cast<const BYTE*>(data),
                          byteSize);
}

__declspec(noinline) LONG WriteRegKeyStringPair(const wchar_t* subKey,
                                                const wchar_t* name1,
                                                const wchar_t* data1,
                                                const wchar_t* name2,
                                                const wchar_t* data2,
                                                bool* outKeyOpened = nullptr) noexcept
{
    HKEY hKey = nullptr;
    LONG err = RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                               subKey,
                               0,
                               nullptr,
                               REG_OPTION_NON_VOLATILE,
                               KEY_WRITE,
                               nullptr,
                               &hKey,
                               nullptr);
    if (err != ERROR_SUCCESS) {
        return err;
    }
    if (outKeyOpened != nullptr) {
        *outKeyOpened = true;
    }
    err = SetRegStringValue(hKey, name1, data1);
    if (err == ERROR_SUCCESS && data2 != nullptr) {
        err = SetRegStringValue(hKey, name2, data2);
    }
    RegCloseKey(hKey);
    return err;
}

LONG DeleteRegTreeIfPresent(HKEY hRoot, const wchar_t* subKey) noexcept
{
    const LONG status = RegDeleteTreeW(hRoot, subKey);
    if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) {
        return ERROR_SUCCESS;
    }
    return status;
}

HRESULT UnregisterComAndAsioKeys() noexcept
{
    const LONG errAsio  = DeleteRegTreeIfPresent(HKEY_LOCAL_MACHINE, kAsioRegSubKey);
    const LONG errClsid = DeleteRegTreeIfPresent(HKEY_LOCAL_MACHINE, kClsidRegSubKey);

    if (errAsio != ERROR_SUCCESS) {
        return HRESULT_FROM_WIN32(errAsio);
    }
    if (errClsid != ERROR_SUCCESS) {
        return HRESULT_FROM_WIN32(errClsid);
    }
    return S_OK;
}

} // namespace

void DllAddRef() noexcept
{
    g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
}

void DllRelease() noexcept
{
    LONG cur = g_dllRefCount.load(std::memory_order_acquire);
    while (cur > 0) {
        if (g_dllRefCount.compare_exchange_weak(cur,
                                                cur - 1,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
            return;
        }
    }
}

LONG DllGetRefCount() noexcept
{
    return g_dllRefCount.load(std::memory_order_acquire);
}

HMODULE DllGetModuleHandle() noexcept
{
    return g_hModule;
}

} // namespace nuddc::asio

BOOL WINAPI DllMain(_In_ HINSTANCE hinstDLL, _In_ DWORD fdwReason, _In_opt_ LPVOID lpReserved)
{
    (void)lpReserved;
    if (fdwReason == DLL_PROCESS_ATTACH) {
        nuddc::asio::g_hModule = hinstDLL;
        // Eliminate loader-lock DllMain notifications on every host UI/decoder thread create/exit.
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

_Use_decl_annotations_
STDAPI DllCanUnloadNow(void)
{
    return (nuddc::asio::DllGetRefCount() <= 0) ? S_OK : S_FALSE;
}

_Use_decl_annotations_
STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv)
{
    if (ppv == nullptr) {
        return E_POINTER;
    }
    *ppv = nullptr;

    if (!IsEqualCLSID(rclsid, nuddc::asio::CLSID_NuddcAsio)) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }

    void* mem = HeapAlloc(GetProcessHeap(), 0, sizeof(nuddc::asio::NuddcClassFactory));
    if (mem == nullptr) {
        return E_OUTOFMEMORY;
    }
    nuddc::asio::NuddcClassFactory* factory = new (mem) nuddc::asio::NuddcClassFactory();

    const HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllRegisterServer(void)
{
    using namespace nuddc::asio;

    wchar_t modulePath[MAX_PATH * 4];
    const DWORD pathLen = GetModuleFileNameW(DllGetModuleHandle(),
                                             modulePath,
                                             static_cast<DWORD>(_countof(modulePath)));
    if (pathLen == 0U || pathLen >= _countof(modulePath)) {
        const DWORD lastErr = GetLastError();
        return HRESULT_FROM_WIN32((lastErr != ERROR_SUCCESS) ? lastErr : ERROR_INSUFFICIENT_BUFFER);
    }

    // Note on WoW64:
    // - 64-bit nuddc_asio64.dll registered via System32\regsvr32 writes to native 64-bit
    //   HKLM\SOFTWARE\Classes\CLSID\... and HKLM\SOFTWARE\ASIO\...
    // - 32-bit nuddc_asio32.dll registered via SysWOW64\regsvr32 is automatically redirected
    //   by Windows WoW64 to HKLM\SOFTWARE\Classes\WOW6432Node\CLSID\... and
    //   HKLM\SOFTWARE\WOW6432Node\ASIO\...
    bool anyKeyOpened = false;
    LONG err = WriteRegKeyStringPair(kClsidRegSubKey,
                                     nullptr,
                                     kAsioRegDriverNameW,
                                     nullptr,
                                     nullptr,
                                     &anyKeyOpened);
    if (err == ERROR_SUCCESS) {
        err = WriteRegKeyStringPair(kInprocServer32SubKey,
                                    nullptr,
                                    modulePath,
                                    L"ThreadingModel",
                                    L"Both",
                                    &anyKeyOpened);
    }
    if (err == ERROR_SUCCESS) {
        err = WriteRegKeyStringPair(kAsioRegSubKey,
                                    L"CLSID",
                                    kAsioClsidString,
                                    L"Description",
                                    kAsioRegDriverNameW,
                                    &anyKeyOpened);
    }
    if (err != ERROR_SUCCESS) {
        if (anyKeyOpened) {
            (void)UnregisterComAndAsioKeys();
        }
        return HRESULT_FROM_WIN32(err);
    }

    return S_OK;
}

STDAPI DllUnregisterServer(void)
{
    return nuddc::asio::UnregisterComAndAsioKeys();
}
