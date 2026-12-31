// SPDX-License-Identifier: GPL-3.0-only
// WATERFALL NU-DDC Minimal ASIO 2.2 Driver
// COM IClassFactory implementation.

#include "class_factory.h"
#include "nuddc_asio.h"

#include <objbase.h>
#include <new>

namespace nuddc::asio {

#if defined(_MSC_VER) && !defined(_DEBUG)
#pragma optimize("t", off)
#pragma optimize("s", on)
#endif

NuddcClassFactory::NuddcClassFactory() noexcept
{
    DllAddRef();
}

NuddcClassFactory::~NuddcClassFactory() noexcept
{
    DllRelease();
}

HRESULT STDMETHODCALLTYPE NuddcClassFactory::QueryInterface(REFIID riid, void** ppvObject)
{
    if (ppvObject == nullptr) {
        return E_POINTER;
    }
    *ppvObject = nullptr;

    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
        *ppvObject = static_cast<IClassFactory*>(this);
        AddRef();
        return S_OK;
    }

    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE NuddcClassFactory::AddRef()
{
    return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
}

ULONG STDMETHODCALLTYPE NuddcClassFactory::Release()
{
    const LONG remaining = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (remaining == 0) {
        // Keep DLL lock count >= 1 across destructor + HeapFree to narrow DllCanUnloadNow races.
        DllAddRef();
        this->~NuddcClassFactory();
        HeapFree(GetProcessHeap(), 0, this);
        DllRelease();
        return 0;
    }
    return static_cast<ULONG>(remaining);
}

HRESULT STDMETHODCALLTYPE NuddcClassFactory::CreateInstance(IUnknown* pUnkOuter,
                                                            REFIID riid,
                                                            void** ppvObject)
{
    if (ppvObject == nullptr) {
        return E_POINTER;
    }
    *ppvObject = nullptr;

    if (pUnkOuter != nullptr) {
        return CLASS_E_NOAGGREGATION;
    }

    void* mem = AllocAlignedHeap(sizeof(NuddcAsioDriver), alignof(NuddcAsioDriver));
    if (mem == nullptr) {
        return E_OUTOFMEMORY;
    }
    NuddcAsioDriver* driver = new (mem) NuddcAsioDriver();

    const HRESULT hr = driver->QueryInterface(riid, ppvObject);
    driver->Release();
    return hr;
}

HRESULT STDMETHODCALLTYPE NuddcClassFactory::LockServer(BOOL fLock)
{
    if (fLock != FALSE) {
        DllAddRef();
    } else {
        DllRelease();
    }
    return S_OK;
}

} // namespace nuddc::asio
