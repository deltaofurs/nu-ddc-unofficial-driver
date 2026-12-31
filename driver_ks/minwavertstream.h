/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * minwavertstream.h - PortCls WaveRT stream declaration for nuddc_ks.sys.
 *
 * Implements IMiniportWaveRTStream, IMiniportWaveRTStreamNotification, and
 * IMiniportWaveRTOutputStream with Dual-MDL separation (PortMdl for UserMode
 * mapping, DmaMdl for parent True Zero-Copy Partial-MDL Isoch DMA), non-
 * interpolated position reporting, packet-based Shared & looped Exclusive
 * streaming, and clean D3/D0 power suspend/resume hooks.
 */
#pragma once

#include "precomp.h"

class CMiniportWaveRT;

class CMiniportWaveRTStream
    : public IMiniportWaveRTStreamNotification
    , public IMiniportWaveRTOutputStream
    , public CUnknown
{
public:
    DECLARE_STD_UNKNOWN();

    explicit CMiniportWaveRTStream(_In_opt_ PUNKNOWN OuterUnknown);
    ~CMiniportWaveRTStream() override;

    _IRQL_requires_(PASSIVE_LEVEL)
    NTSTATUS Init(
        _In_ PNUDDC_KS_ADAPTER Adapter,
        _In_ CMiniportWaveRT*  Miniport,
        _In_ PPORTWAVERTSTREAM PortStream,
        _In_ ULONG             SampleRateHz,
        _In_ ULONG             ContainerBitsPerSample,
        _In_ ULONG             ValidBitsPerSample
    );

    /* Power management hooks invoked by CAdapterCommon under StreamLock (PASSIVE_LEVEL) */
    _IRQL_requires_(PASSIVE_LEVEL)
    VOID OnPowerSuspendLocked();

    _IRQL_requires_(PASSIVE_LEVEL)
    VOID OnPowerResumeLocked();

    /* IMiniportWaveRTStream methods */
    STDMETHODIMP_(NTSTATUS) AllocateAudioBuffer(
        _In_  ULONG                RequestedSize,
        _Out_ PMDL*                AudioBufferMdl,
        _Out_ ULONG*               ActualSize,
        _Out_ ULONG*               OffsetFromFirstPage,
        _Out_ MEMORY_CACHING_TYPE* CacheType
    ) override;

    STDMETHODIMP_(VOID) FreeAudioBuffer(
        _In_opt_ PMDL AudioBufferMdl,
        _In_     ULONG BufferSize
    ) override;

    STDMETHODIMP_(VOID) GetHWLatency(
        _Out_ KSRTAUDIO_HWLATENCY* hwLatency
    ) override;

    STDMETHODIMP_(NTSTATUS) GetPositionRegister(
        _Out_ KSRTAUDIO_HWREGISTER* Register
    ) override;

    STDMETHODIMP_(NTSTATUS) GetClockRegister(
        _Out_ KSRTAUDIO_HWREGISTER* Register
    ) override;

    __declspec(safebuffers)
    STDMETHODIMP_(NTSTATUS) GetPosition(
        _Out_ PKSAUDIO_POSITION Position
    ) override;

    STDMETHODIMP_(NTSTATUS) SetFormat(
        _In_ PKSDATAFORMAT DataFormat
    ) override;

    STDMETHODIMP_(NTSTATUS) SetState(
        _In_ KSSTATE State
    ) override;

    /* IMiniportWaveRTStreamNotification methods */
    STDMETHODIMP_(NTSTATUS) AllocateBufferWithNotification(
        _In_  ULONG                NotificationCount,
        _In_  ULONG                RequestedSize,
        _Out_ PMDL*                AudioBufferMdl,
        _Out_ ULONG*               ActualSize,
        _Out_ ULONG*               OffsetFromFirstPage,
        _Out_ MEMORY_CACHING_TYPE* CacheType
    ) override;

    STDMETHODIMP_(VOID) FreeBufferWithNotification(
        _In_opt_ PMDL AudioBufferMdl,
        _In_     ULONG BufferSize
    ) override;

    STDMETHODIMP_(NTSTATUS) RegisterNotificationEvent(
        _In_ PKEVENT NotificationEvent
    ) override;

    STDMETHODIMP_(NTSTATUS) UnregisterNotificationEvent(
        _In_ PKEVENT NotificationEvent
    ) override;

    /* IMiniportWaveRTOutputStream methods */
    STDMETHODIMP_(NTSTATUS) SetWritePacket(
        _In_ ULONG PacketNumber,
        _In_ DWORD Flags,
        _In_ ULONG EosPacketLength
    ) override;

    __declspec(safebuffers)
    STDMETHODIMP_(NTSTATUS) GetOutputStreamPresentationPosition(
        _Out_ KSAUDIO_PRESENTATION_POSITION* pPresentationPosition
    ) override;

    __declspec(safebuffers)
    STDMETHODIMP_(NTSTATUS) GetPacketCount(
        _Out_ ULONG* pPacketCount
    ) override;

private:
    _IRQL_requires_(PASSIVE_LEVEL)
    NTSTATUS AllocateBufferInternal(
        _In_  ULONG                NotificationCount,
        _In_  ULONG                RequestedSize,
        _Out_ PMDL*                AudioBufferMdl,
        _Out_ ULONG*               ActualSize,
        _Out_ ULONG*               OffsetFromFirstPage,
        _Out_ MEMORY_CACHING_TYPE* CacheType
    );

    _IRQL_requires_(PASSIVE_LEVEL)
    VOID FreeBufferInternal();

    /* Non-paged Hot-4 shared position query helper */
    _IRQL_requires_max_(DISPATCH_LEVEL)
    __declspec(noinline)
    NTSTATUS QueryBusPositionFast(_Out_ PNUDDC_KS_POSITION OutPos) const;

    /* Non-paged local notification event helpers (D0 resume failure wakeup & teardown) */
    _IRQL_requires_max_(DISPATCH_LEVEL)
    VOID TrackLocalNotifyEvent(_In_ PKEVENT NotificationEvent);

    _IRQL_requires_max_(DISPATCH_LEVEL)
    VOID UntrackLocalNotifyEvent(_In_ PKEVENT NotificationEvent);

    _IRQL_requires_max_(DISPATCH_LEVEL)
    VOID ProcessLocalNotifyEvents(_In_ BOOLEAN SignalAndKeep);

    /* Hot-4 fields packed contiguously for single-CL access (48B, pinned by m_Adapter COM ref) */
    PVOID                         m_StreamHandle;
    PVOID                         m_BusContext;
    PFN_NUDDC_KS_GET_POSITION     m_BusGetPosition;
    PFN_NUDDC_KS_SET_WRITE_PACKET m_BusSetWritePacket;
    const volatile LONG*          m_pDeviceRemoved;
    volatile LONG                 m_RunningForPoll; /* 1 only while KSSTATE_RUN && !m_SuspendedForPower */
    volatile LONG                 m_ResumeFailed;   /* 1 when D0 resume StartWaveRtStream failed */

    PNUDDC_KS_ADAPTER m_Adapter;
    CMiniportWaveRT*  m_Miniport;
    PPORTWAVERTSTREAM m_PortStream;

    ULONG             m_SampleRateHz;
    ULONG             m_FrameStrideBytes;
    ULONG             m_ValidBitsPerSample;
    KSSTATE           m_State;
    BOOLEAN           m_SuspendedForPower;
    BOOLEAN           m_RunFailedSinceStop;
    BOOLEAN           m_RegisteredWithAdapter;

    /* Local SpinLock-protected copy of registered WaveRT events for D0-resume failure wakeup */
    KSPIN_LOCK        m_EventLock;
    PKEVENT           m_NotifyEvents[NUDDC_KS_MAX_NOTIFY_EVENTS];
    ULONG             m_NotifyEventCount;

    /* Dual-MDL WaveRT cyclic buffer state */
    PVOID             m_KernelVa;
    SIZE_T            m_AllocBytes;
    PMDL              m_PortMdl;
    PMDL              m_DmaMdl;
    BOOLEAN           m_IsContiguous;
    BOOLEAN           m_BufferAttached;
};
