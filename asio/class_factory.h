// SPDX-License-Identifier: GPL-3.0-only
// WATERFALL NU-DDC Minimal ASIO 2.2 Driver
// COM IClassFactory & DLL reference counting / CLSID definitions.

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

namespace nuddc::asio {

// Dedicated public-edition COM CLSID (independent of vendor & private builds):
// {6E3D7A41-9B12-4F8C-A310-20B130660012}
inline constexpr GUID CLSID_NuddcAsio = {
    0x6e3d7a41UL, 0x9b12U, 0x4f8cU,
    { 0xa3U, 0x10U, 0x20U, 0xb1U, 0x30U, 0x66U, 0x00U, 0x12U }
};

inline constexpr wchar_t kAsioClsidString[]     = L"{6E3D7A41-9B12-4F8C-A310-20B130660012}";
inline constexpr wchar_t kAsioRegDriverNameW[]  = L"NU-DDC Unofficial Minimal";
inline constexpr char    kAsioDriverNameA[]     = "NU-DDC Unofficial Minimal";

// Global DLL lock/object lifetime helpers (defined in dllmain.cpp)
void    DllAddRef() noexcept;
void    DllRelease() noexcept;
LONG    DllGetRefCount() noexcept;
HMODULE DllGetModuleHandle() noexcept;

class NuddcClassFactory final : public IClassFactory {
public:
    NuddcClassFactory() noexcept;
    ~NuddcClassFactory() noexcept;

    NuddcClassFactory(const NuddcClassFactory&) = delete;
    NuddcClassFactory& operator=(const NuddcClassFactory&) = delete;

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;
    ULONG   STDMETHODCALLTYPE AddRef() override;
    ULONG   STDMETHODCALLTYPE Release() override;

    // IClassFactory
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter,
                                             REFIID riid,
                                             void** ppvObject) override;
    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override;

private:
    std::atomic<LONG> m_refCount{1};
};

} // namespace nuddc::asio
