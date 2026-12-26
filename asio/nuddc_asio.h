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
#include <cstdint>

#include "nuddc_abi.h"
#include "interleave_simd.h"
#include "mmcss_thread.h"

#pragma warning(push)
#pragma warning(disable : 4100 4201 4996)
#include "iasiodrv.h"
#pragma warning(pop)

namespace nuddc::asio {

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
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;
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
    static bool  OnPrefBufCheckThunk(void* ctx) noexcept;
    static DWORD WINAPI ResetNotifierThreadProc(LPVOID param) noexcept;
    static DWORD WINAPI LatencyNotifierThreadProc(LPVOID param) noexcept;
    static DWORD WINAPI BufferResetNotifierThreadProc(LPVOID param) noexcept;
    static DWORD WINAPI PanelWatcherThreadProc(LPVOID param) noexcept;
    static void  DeferredDestroyTrampoline(void* ctx) noexcept;

    bool      TryAddRef() noexcept;
    void      LaunchAsyncResetNotifier(AsioMessageFn asioMessage) noexcept;
    void      LaunchAsyncLatenciesChangedNotifier(AsioMessageFn asioMessage) noexcept;
    void      LaunchAsyncBufferResetNotifier(AsioMessageFn asioMessage,
                                             uint64_t expectedBufGen) noexcept;
    bool      CheckAndNotifyPreferredBufferChange(uint64_t expectedBufGen) noexcept;
    void      StartPanelWatcherLocked(HANDLE hProcess, uint64_t expectedBufGen) noexcept;
    void      StopPanelWatcherLocked() noexcept;
    bool      EnumerateDevicePath() noexcept;
    bool      OpenDeviceHandle() noexcept;
    void      CloseDeviceHandle() noexcept;
    void      UnlockShmLocked() noexcept;
    void      EnsureShmActiveRangeLocked(size_t desiredBytes) noexcept;
    void      CloseNotifyEvent() noexcept;
    void      CloseEvents() noexcept;
    void      FreeDoubleBuffers(bool releaseBackingVa) noexcept;
    void      ReleaseStreamAndReopenHandle() noexcept;
    void      Shutdown() noexcept;
    void      SignalPendingIoCancel() noexcept;

    bool      QueryCaps() noexcept;
    bool      QueryStatsBestEffortLocked(NUDDC_STATS_OUT& outStats) const noexcept;
    bool      QueryStatsBestEffort(NUDDC_STATS_OUT& outStats) const noexcept;
    bool      ApplyFormatToKernel(uint32_t sampleRateHz,
                                  uint32_t bufferFrames,
                                  DWORD* outLastError = nullptr) noexcept;
    uint32_t  ResolveSupportedRateHz(ASIOSampleRate rate) const noexcept;
    void      ResolveEffectiveAsioUrbAndQueue(uint32_t sampleRateHz,
                                              uint32_t& outUrbMs,
                                              uint32_t& outQueueCount,
                                              uint32_t* outBatchMult = nullptr) const noexcept;
    uint32_t  ComputeUsbQueueFrames(uint32_t sampleRateHz) const noexcept;
    void      SetErrorMessage(const char* fmt, ...) noexcept;

    std::atomic<LONG>   m_refCount{1};

    // Recursive lifecycle mutex serializing init/createBuffers/start/stop/disposeBuffers/
    // Shutdown/setSampleRate. Strict lock order: m_lifecycleLock -> m_shmLock.
    // RunLoop, getSamplePosition, getLatencies, and outputReady NEVER acquire m_lifecycleLock.
    mutable CRITICAL_SECTION m_lifecycleLock{};

    // Device & kernel communication state (fixed path buffer: zero heap / zero MSVCP140)
    wchar_t             m_devicePath[512] = {};
    HANDLE              m_hDevice        = INVALID_HANDLE_VALUE;
    HANDLE              m_hNotifyEvent   = nullptr;
    HANDLE              m_hIoCancelEvent = nullptr;
    NUDDC_CAPS_OUT      m_caps{};
    std::atomic<bool>   m_initialized{false};
    bool                m_streamOpened       = false;
    bool                m_buffersCreated     = false;
    bool                m_needsFormatReapply = false;

    // Shared memory view mapped by IOCTL_NUDDC_OPEN_STREAM (unmapped in EvtFileCleanup).
    // m_shmLock guards m_shmHeader mapping lifetime between concurrent getSamplePosition()
    // shared readers and disposeBuffers()/Shutdown() exclusive teardown (never held across
    // m_workerThread.Stop(), eliminating any deadlock with audio callback queries).
    // Isolated on its own 64B cache line so UI getSamplePosition() SRWLOCK traffic never
    // false-shares with audio worker outputReady() / worker state.
    alignas(64) mutable SRWLOCK m_shmLock    = SRWLOCK_INIT;
    uint8_t*            m_shmBase            = nullptr;
    NUDDC_SHM_HEADER*   m_shmHeader          = nullptr;
    int32_t*            m_ringBase           = nullptr;
    uint32_t            m_ringCapacityFrames = 0;
    size_t              m_shmTotalBytes      = 0;
    size_t              m_shmLockedBytes     = 0;
    size_t              m_shmTouchedBytes    = 0;

    // Stream parameters & double buffers (single contiguous VirtualAlloc + VirtualLock, 64B aligned)
    alignas(64) std::atomic<uint32_t> m_sampleRateHz{44100U};
    std::atomic<bool>     m_running{false};
    std::atomic<bool>     m_cancelPendingIo{false};
    std::atomic<bool>     m_stoppingWorker{false};
    std::atomic<bool>     m_doubleBufNeedsZero{false};
    std::atomic<uint64_t> m_resetGen{0ULL};
    std::atomic<uint64_t> m_activeStreamResetGen{0ULL};
    std::atomic<uint64_t> m_bufferGen{0ULL};
    std::atomic<bool>     m_deferredDestroy{false};
    std::atomic<HMODULE>  m_deferredDestroyModule{nullptr};
    std::atomic<uint32_t> m_bufferSize{0U};
    std::atomic<uint32_t> m_lockDelaySamples{8U};
    std::atomic<uint32_t> m_cachedUrbMs{16U};
    std::atomic<uint32_t> m_cachedQueueCount{3U};
    std::atomic<uint32_t> m_cachedBatchMult{1U};
    std::atomic<uint32_t> m_lastObservedPrefBufRegVal{NUDDC_PREF_BUF_AUTO};
    std::atomic<uint32_t> m_lastQueriedPrefBuf{0U};
    std::atomic<bool>     m_hostSupportsLatenciesChanged{false};
    std::atomic<bool>     m_hostSupportsResetRequest{false};
    std::atomic<bool>     m_latencyNotifyInFlight{false};
    std::atomic<bool>     m_latencyNotifyPending{false};
    bool                  m_hostFollowedPreferredBuf = false;
    uint32_t              m_lastRateResetReqTargetBuf = 0U;
    HANDLE                m_hPanelWatcherThread       = nullptr;
    HANDLE                m_hPanelWatcherCancelEvent  = nullptr;
    PersistentVaBuffer  m_doubleBuf;
    bool                m_driverObjLocked      = false;
    bool                m_dllTextPinHeld       = false;
    bool                m_channelActive[2]     = { false, false };
    int32_t*            m_channelBuffers[2][2] = { {nullptr, nullptr}, {nullptr, nullptr} };

    // Host callbacks & SIMD dispatcher
    ASIOCallbacks       m_callbacks{};
    bool                m_useTimeInfo          = false;
    StereoInterleaveFn  m_interleaveFn         = nullptr;

    // Real-time MMCSS worker thread
    MmcssAudioThread    m_workerThread;

    // Last human-readable error message (max kASIOErrorMessageLength = 124 bytes)
    char                m_errorMessage[kASIOErrorMessageLength] = {};
};
#pragma warning(pop)

static_assert(alignof(MmcssAudioThread) == 64U, "MmcssAudioThread must be 64B-aligned");
static_assert(alignof(NuddcAsioDriver) == 64U, "NuddcAsioDriver must be 64B-aligned");
static_assert(alignof(NuddcAsioDriver) <= 4096U, "NuddcAsioDriver must fit VirtualAlloc page alignment");

} // namespace nuddc::asio
