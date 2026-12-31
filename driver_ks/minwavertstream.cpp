/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * minwavertstream.cpp - PortCls WaveRT stream implementation for nuddc_ks.sys.
 *
 * Bridges WASAPI Shared (Packet-based) and WASAPI Exclusive (Event-driven &
 * Push/Looped) directly onto parent nuddc_drv.sys True Zero-Copy Partial-MDL
 * Isoch DMA engine via Dual-MDL separation (PortMdl vs DmaMdl).
 */
#include "minwavertstream.h"
#include "minwavert.h"

#pragma code_seg("PAGE")

CMiniportWaveRTStream::CMiniportWaveRTStream(
    _In_opt_ PUNKNOWN OuterUnknown
)
    : CUnknown(OuterUnknown)
    , m_StreamHandle(NULL)
    , m_BusContext(NULL)
    , m_BusGetPosition(NULL)
    , m_BusSetWritePacket(NULL)
    , m_pDeviceRemoved(NULL)
    , m_RunningForPoll(0L)
    , m_ResumeFailed(0L)
    , m_Adapter(NULL)
    , m_Miniport(NULL)
    , m_PortStream(NULL)
    , m_SampleRateHz(0UL)
    , m_FrameStrideBytes(NUDDC_FRAME_STRIDE_BYTES)
    , m_ValidBitsPerSample(32UL)
    , m_State(KSSTATE_STOP)
    , m_SuspendedForPower(FALSE)
    , m_RunFailedSinceStop(FALSE)
    , m_RegisteredWithAdapter(FALSE)
    , m_NotifyEventCount(0UL)
    , m_KernelVa(NULL)
    , m_AllocBytes(0)
    , m_PortMdl(NULL)
    , m_DmaMdl(NULL)
    , m_IsContiguous(FALSE)
    , m_BufferAttached(FALSE)
{
    PAGED_CODE();
    KeInitializeSpinLock(&m_EventLock);
    RtlZeroMemory(m_NotifyEvents, sizeof(m_NotifyEvents));
}

CMiniportWaveRTStream::~CMiniportWaveRTStream()
{
    PAGED_CODE();

    if (m_Adapter != NULL) {
        if (m_RegisteredWithAdapter) {
            m_Adapter->UnregisterActiveStream(this);
            m_RegisteredWithAdapter = FALSE;
        }

        m_Adapter->AcquireStreamLock();
        WriteRelease(&m_RunningForPoll, 0L);
        WriteRelease(&m_ResumeFailed, 0L);
        FreeBufferInternal();
        if (m_StreamHandle != NULL) {
            if (m_State != KSSTATE_STOP) {
                m_Adapter->StopWaveRtStream(m_StreamHandle, TRUE);
                m_State = KSSTATE_STOP;
            }
            m_Adapter->CloseWaveRtStream(m_StreamHandle);
            m_StreamHandle = NULL;
        }
        m_SuspendedForPower  = FALSE;
        m_RunFailedSinceStop = FALSE;
        m_Adapter->ReleaseStreamLock();
    }

    ProcessLocalNotifyEvents(FALSE);

    m_BusContext        = NULL;
    m_BusGetPosition    = NULL;
    m_BusSetWritePacket = NULL;
    m_pDeviceRemoved    = NULL;

    NuddcReleaseUnknown(reinterpret_cast<PUNKNOWN*>(&m_PortStream));
    NuddcReleaseUnknown(reinterpret_cast<PUNKNOWN*>(&m_Miniport));
    NuddcReleaseUnknown(reinterpret_cast<PUNKNOWN*>(&m_Adapter));
}

STDMETHODIMP
CMiniportWaveRTStream::NonDelegatingQueryInterface(
    _In_         REFIID Interface,
    _COM_Outptr_ PVOID* Object
)
{
    PAGED_CODE();

    const NUDDC_QI_ENTRY entries[4] = {
        { &IID_IUnknown,                        static_cast<PUNKNOWN>(static_cast<PMINIPORTWAVERTSTREAMNOTIFICATION>(this)) },
        { &IID_IMiniportWaveRTStream,           static_cast<PMINIPORTWAVERTSTREAM>(static_cast<PMINIPORTWAVERTSTREAMNOTIFICATION>(this)) },
        { &IID_IMiniportWaveRTStreamNotification, static_cast<PMINIPORTWAVERTSTREAMNOTIFICATION>(this) },
        { &IID_IMiniportWaveRTOutputStream,     static_cast<IMiniportWaveRTOutputStream*>(this) }
    };
    return NuddcQueryInterfaceTable(entries, ARRAYSIZE(entries), Interface, Object);
}

_Use_decl_annotations_
NTSTATUS
CMiniportWaveRTStream::Init(
    PNUDDC_KS_ADAPTER Adapter,
    CMiniportWaveRT*  Miniport,
    PPORTWAVERTSTREAM PortStream,
    ULONG             SampleRateHz,
    ULONG             ContainerBitsPerSample,
    ULONG             ValidBitsPerSample
)
{
    PAGED_CODE();

    if (Adapter == NULL || Miniport == NULL || PortStream == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (ContainerBitsPerSample != 32UL &&
        ContainerBitsPerSample != 24UL &&
        ContainerBitsPerSample != 16UL) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Cache direct non-virtual bus hot-path handles (lifetime pinned by m_Adapter COM ref) */
    NUDDC_KS_FAST_BUS_HANDLES fastBus;
    NTSTATUS status = Adapter->GetFastBusHandles(&fastBus);
    if (!NT_SUCCESS(status) ||
        fastBus.GetPosition == NULL ||
        fastBus.SetWritePacket == NULL ||
        fastBus.DeviceRemovedFlag == NULL) {
        NUDDC_KS_LOG_WARN("Adapter GetFastBusHandles failed: 0x%08X", status);
        return NT_SUCCESS(status) ? STATUS_DEVICE_REMOVED : status;
    }

    /* Register pin slot with parent (does NOT claim ActiveStreamOwner until KSSTATE_RUN) */
    PVOID streamHandle = NULL;
    status = Adapter->OpenWaveRtStream(&streamHandle);
    if (!NT_SUCCESS(status)) {
        NUDDC_KS_LOG_WARN("Parent OpenWaveRtStream failed: 0x%08X", status);
        return status;
    }

    m_Adapter = Adapter;
    m_Adapter->AddRef();

    m_Miniport = Miniport;
    m_Miniport->AddRef();

    m_PortStream = PortStream;
    m_PortStream->AddRef();

    m_BusContext             = fastBus.BusContext;
    m_BusGetPosition         = fastBus.GetPosition;
    m_BusSetWritePacket      = fastBus.SetWritePacket;
    m_pDeviceRemoved         = fastBus.DeviceRemovedFlag;
    m_StreamHandle           = streamHandle;
    m_SampleRateHz           = SampleRateHz;
    m_FrameStrideBytes       = (ContainerBitsPerSample / 8UL) * NUDDC_CHANNELS;
    m_ValidBitsPerSample     = ValidBitsPerSample;
    m_RunFailedSinceStop     = FALSE;
    WriteRelease(&m_ResumeFailed, 0L);

    m_Adapter->RegisterActiveStream(this);
    m_RegisteredWithAdapter = TRUE;

    NUDDC_KS_LOG_INFO("CMiniportWaveRTStream::Init OK (Rate=%u Container=%u ValidBits=%u Stride=%u Handle=%p)",
        m_SampleRateHz, ContainerBitsPerSample, m_ValidBitsPerSample, m_FrameStrideBytes, m_StreamHandle);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID
CMiniportWaveRTStream::OnPowerSuspendLocked()
{
    PAGED_CODE();

    if (m_State == KSSTATE_RUN && !m_SuspendedForPower && m_StreamHandle != NULL) {
        WriteRelease(&m_RunningForPoll, 0L);
        WriteRelease(&m_ResumeFailed, 0L);
        m_SuspendedForPower = TRUE;
        m_Adapter->StopWaveRtStream(m_StreamHandle, FALSE);
    }
}

_Use_decl_annotations_
VOID
CMiniportWaveRTStream::OnPowerResumeLocked()
{
    PAGED_CODE();

    if (m_SuspendedForPower) {
        m_SuspendedForPower = FALSE;
        if (m_State == KSSTATE_RUN) {
            NTSTATUS status = STATUS_DEVICE_REMOVED;
            if (m_BufferAttached && m_StreamHandle != NULL && !m_Adapter->IsDeviceRemoved()) {
                status = m_Adapter->StartWaveRtStream(
                    m_StreamHandle,
                    m_SampleRateHz,
                    m_ValidBitsPerSample
                );
            }
            if (NT_SUCCESS(status)) {
                m_RunFailedSinceStop = FALSE;
                WriteRelease(&m_ResumeFailed, 0L);
                WriteRelease(&m_RunningForPoll, 1L);
            } else {
                NUDDC_KS_LOG_WARN("D0 resume StartWaveRtStream failed: 0x%08X", status);
                WriteRelease(&m_RunningForPoll, 0L);
                WriteRelease(&m_ResumeFailed, 1L);
                m_RunFailedSinceStop = TRUE;
                m_State = (status == STATUS_DEVICE_REMOVED) ? KSSTATE_STOP : KSSTATE_PAUSE;
                /* Wake waiting WaveRT clients immediately so audiodg/apps never hang */
                ProcessLocalNotifyEvents(TRUE);
            }
        }
    }
}

_Use_decl_annotations_
NTSTATUS
CMiniportWaveRTStream::AllocateBufferInternal(
    ULONG                NotificationCount,
    ULONG                RequestedSize,
    PMDL*                AudioBufferMdl,
    ULONG*               ActualSize,
    ULONG*               OffsetFromFirstPage,
    MEMORY_CACHING_TYPE* CacheType
)
{
    PAGED_CODE();

    if (AudioBufferMdl == NULL ||
        ActualSize == NULL ||
        OffsetFromFirstPage == NULL ||
        CacheType == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    *AudioBufferMdl      = NULL;
    *ActualSize          = 0UL;
    *OffsetFromFirstPage = 0UL;
    *CacheType           = MmCached;

    if (m_Adapter == NULL || m_StreamHandle == NULL) {
        return STATUS_DEVICE_REMOVED;
    }

    if (RequestedSize < 4UL ||
        NotificationCount > NUDDC_KS_MAX_NOTIFY_EVENTS) {
        return STATUS_INVALID_PARAMETER;
    }

    PVOID    kernelVa     = NULL;
    BOOLEAN  isContiguous = FALSE;
    BOOLEAN  isBelow4GB   = FALSE;
    BOOLEAN  no64kSplit   = FALSE;
    NTSTATUS status       = STATUS_SUCCESS;

    m_Adapter->AcquireStreamLock();

    if (m_Adapter->IsDeviceRemoved()) {
        status = STATUS_DEVICE_REMOVED;
        goto Fail;
    }

    if (m_State == KSSTATE_RUN || m_KernelVa != NULL || m_PortMdl != NULL || m_DmaMdl != NULL) {
        status = STATUS_INVALID_DEVICE_STATE;
        goto Fail;
    }

    const ULONG frameStride = (m_FrameStrideBytes == 4UL || m_FrameStrideBytes == 6UL)
                              ? m_FrameStrideBytes
                              : NUDDC_FRAME_STRIDE_BYTES;
    if (RequestedSize < frameStride) {
        status = STATUS_INVALID_PARAMETER;
        goto Fail;
    }

    const ULONG effectiveNotif  = (NotificationCount > 0UL) ? NotificationCount : 1UL;
    const ULONG alignBytes      = frameStride * effectiveNotif;
    /*
     * Floor each WaveRT period to >= 3 ms using integer floor (NOT ceil, so
     * 44.1/176.4/352.8 kHz RAW 3 ms requests of 132/529/1058 fr/period stay
     * exact) across at least 2 periods (Push mode gets 6 ms total = 3 ms
     * half-buffer). Prevents legacy Exclusive clients bypassing
     * PacketSize_Constraints2 from allocating 1-2 ms/period with zero DMA
     * overwrite margin against 1 ms x Q2 (2 ms) minimum in-flight URBs.
     * Read m_SampleRateHz strictly under AcquireStreamLock() (serialized with SetFormat).
     */
    const ULONG minPeriodFrames = (m_SampleRateHz * 3UL) / 1000UL;
    const ULONG minPeriods      = (effectiveNotif >= 2UL) ? effectiveNotif : 2UL;
    const ULONG rawFloorFrames  = minPeriodFrames * minPeriods;
    const ULONG minFloorFrames  = (rawFloorFrames > 64UL) ? rawFloorFrames : 64UL;
    const ULONG minRawBytes     = minFloorFrames * frameStride;
    const ULONG maxAlignedBytes = (NUDDC_KS_MAX_WAVERT_BYTES / alignBytes) * alignBytes;
    ULONG       minFloorBytes   = ((minRawBytes + alignBytes - 1UL) / alignBytes) * alignBytes;
    if (minFloorBytes > maxAlignedBytes) {
        minFloorBytes = maxAlignedBytes;
    }

    /*
     * WDK WaveRT contract: ActualSize MUST be >= RequestedSize and aligned to
     * (frameStride * effectiveNotif). Reject oversize requests cleanly rather than
     * silently clamping below RequestedSize; maxAlignedBytes <= NUDDC_KS_MAX_WAVERT_BYTES
     * so checking RequestedSize > maxAlignedBytes prevents ULONG overflow on round-up.
     */
    if (RequestedSize > maxAlignedBytes) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Fail;
    }

    const ULONG roundedReq  = ((RequestedSize + alignBytes - 1UL) / alignBytes) * alignBytes;
    const ULONG actualBytes = (roundedReq >= minFloorBytes) ? roundedReq : minFloorBytes;

    /* Round physical allocation up to full PAGE_SIZE multiples to prevent tail-page disclosure */
    const SIZE_T allocBytes = ROUND_TO_PAGES(static_cast<SIZE_T>(actualBytes));

    const BOOLEAN wantNo64kSplit = (allocBytes <= static_cast<SIZE_T>(0x10000U)) ? TRUE : FALSE;

    PHYSICAL_ADDRESS lowAddr;
    PHYSICAL_ADDRESS highAddr;
    PHYSICAL_ADDRESS boundary;
    lowAddr.QuadPart = 0LL;

    /*
     * 32-bit xHCI <4 GB physical contiguous preference + 64 KB physical
     * boundary guard (0% xHCI TRB splits on <= 64 KB WaveRT buffers).
     * Strictly PASSIVE_LEVEL allocation priority waterfall:
     *   tier 0: <4 GB + 64 KB boundary (when allocBytes <= 64 KB)
     *   tier 1: Any   + 64 KB boundary (when allocBytes <= 64 KB)
     *   tier 2: <4 GB, no 64 KB boundary
     *   tier 3: Any,   no 64 KB boundary
     *   fallback: ExAllocatePool2(POOL_FLAG_NON_PAGED)
     */
    for (ULONG tier = 0UL; tier < 4UL; ++tier) {
        const BOOLEAN use64k  = (tier < 2UL) ? TRUE : FALSE;
        const BOOLEAN below4g = ((tier & 1UL) == 0UL) ? TRUE : FALSE;
        if (use64k && !wantNo64kSplit) {
            continue;
        }
        highAddr.QuadPart = below4g ? 0xFFFFFFFFLL : -1LL;
        boundary.QuadPart = use64k ? 0x10000LL : 0LL;
        kernelVa = MmAllocateContiguousNodeMemory(
            allocBytes,
            lowAddr,
            highAddr,
            boundary,
            PAGE_READWRITE,
            MM_ANY_NODE_OK
        );
        if (kernelVa != NULL) {
            isContiguous = TRUE;
            isBelow4GB   = below4g;
            no64kSplit   = use64k;
            break;
        }
    }

    if (kernelVa != NULL) {
        RtlZeroMemory(kernelVa, allocBytes);
    } else {
        kernelVa = ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            allocBytes,
            NUDDC_KS_TAG_BUF
        );
    }

    if (kernelVa == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Fail;
    }

    m_KernelVa     = kernelVa;
    m_AllocBytes   = allocBytes;
    m_IsContiguous = isContiguous;

    if ((reinterpret_cast<ULONG_PTR>(kernelVa) & (PAGE_SIZE - 1)) != 0) {
        NUDDC_KS_LOG_ERR("WaveRT buffer not page-aligned: %p", kernelVa);
        status = STATUS_INTERNAL_ERROR;
        goto FailFree;
    }

    /* Dual-MDL separation:
     *   PortMdl -> returned to portcls.sys exclusively for UserMode mapping
     *   DmaMdl  -> attached to parent nuddc_drv.sys exclusively for IoBuildPartialMdl DMA */
    {
        PMDL* mdls[2] = { &m_PortMdl, &m_DmaMdl };
        for (ULONG m = 0UL; m < 2UL; ++m) {
            *mdls[m] = IoAllocateMdl(kernelVa, actualBytes, FALSE, FALSE, NULL);
            if (*mdls[m] == NULL) {
                status = STATUS_INSUFFICIENT_RESOURCES;
                goto FailFree;
            }
            MmBuildMdlForNonPagedPool(*mdls[m]);
        }
    }

    NUDDC_KS_BUFFER_DESC bufDesc;
    RtlZeroMemory(&bufDesc, sizeof(bufDesc));
    bufDesc.DmaMdl             = m_DmaMdl;
    bufDesc.KernelVa           = kernelVa;
    bufDesc.ActualBytes        = actualBytes;
    bufDesc.NotificationCount  = NotificationCount;
    bufDesc.IsContiguous       = isContiguous ? 1U : 0U;
    bufDesc.IsBelow4GB         = isBelow4GB ? 1U : 0U;
    bufDesc.No64kBoundarySplit = no64kSplit ? 1U : 0U;
    bufDesc.FrameStrideBytes   = static_cast<uint8_t>(frameStride);

    status = m_Adapter->AttachWaveRtBuffer(m_StreamHandle, &bufDesc);
    if (!NT_SUCCESS(status)) {
        NUDDC_KS_LOG_ERR("Parent AttachWaveRtBuffer failed: 0x%08X", status);
        goto FailFree;
    }

    m_BufferAttached = TRUE;
    *AudioBufferMdl  = m_PortMdl;
    *ActualSize      = actualBytes;

    m_Adapter->ReleaseStreamLock();

    NUDDC_KS_LOG_INFO("WaveRT buffer allocated: Actual=%u Alloc=%u Notif=%u Contig=%u Below4GB=%u No64kSplit=%u",
        actualBytes, static_cast<ULONG>(allocBytes), NotificationCount,
        (unsigned)isContiguous, (unsigned)isBelow4GB, (unsigned)no64kSplit);
    return STATUS_SUCCESS;

FailFree:
    FreeBufferInternal();
Fail:
    m_Adapter->ReleaseStreamLock();
    return status;
}

_Use_decl_annotations_
VOID
CMiniportWaveRTStream::FreeBufferInternal()
{
    PAGED_CODE();

    /* Strict teardown order:
     * 1. Parent DetachWaveRtBuffer (stops & drains ALL URBs => 0 PartialMdl refs)
     * 2. IoFreeMdl(DmaMdl)
     * 3. IoFreeMdl(PortMdl)
     * 4. Free backing non-paged memory */
    if (m_BufferAttached && m_Adapter != NULL && m_StreamHandle != NULL) {
        WriteRelease(&m_RunningForPoll, 0L);
        WriteRelease(&m_ResumeFailed, 0L);
        m_Adapter->DetachWaveRtBuffer(m_StreamHandle);
        m_BufferAttached = FALSE;
        /* DetachWaveRtBuffer stops/drains any running USB stream; keep m_State synchronized
         * so a subsequent re-allocate + SetState(KSSTATE_RUN) always starts cleanly. */
        if (m_State == KSSTATE_RUN) {
            m_State = KSSTATE_STOP;
        }
        m_SuspendedForPower  = FALSE;
        m_RunFailedSinceStop = FALSE;
    }

    if (m_DmaMdl != NULL) {
        IoFreeMdl(m_DmaMdl);
        m_DmaMdl = NULL;
    }

    if (m_PortMdl != NULL) {
        IoFreeMdl(m_PortMdl);
        m_PortMdl = NULL;
    }

    if (m_KernelVa != NULL) {
        if (m_IsContiguous) {
            MmFreeContiguousMemory(m_KernelVa);
        } else {
            ExFreePoolWithTag(m_KernelVa, NUDDC_KS_TAG_BUF);
        }
        m_KernelVa = NULL;
    }

    m_AllocBytes        = 0;
    m_IsContiguous      = FALSE;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::AllocateAudioBuffer(
    _In_  ULONG                RequestedSize,
    _Out_ PMDL*                AudioBufferMdl,
    _Out_ ULONG*               ActualSize,
    _Out_ ULONG*               OffsetFromFirstPage,
    _Out_ MEMORY_CACHING_TYPE* CacheType
)
{
    PAGED_CODE();
    return AllocateBufferInternal(
        0UL,
        RequestedSize,
        AudioBufferMdl,
        ActualSize,
        OffsetFromFirstPage,
        CacheType
    );
}

STDMETHODIMP_(VOID)
CMiniportWaveRTStream::FreeAudioBuffer(
    _In_opt_ PMDL  AudioBufferMdl,
    _In_     ULONG BufferSize
)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(BufferSize);

    if (m_Adapter == NULL) {
        return;
    }

    m_Adapter->AcquireStreamLock();
    if (AudioBufferMdl != NULL && m_PortMdl != NULL && AudioBufferMdl != m_PortMdl) {
        NUDDC_KS_LOG_WARN("FreeAudioBuffer MDL mismatch: passed=%p tracked=%p",
            AudioBufferMdl, m_PortMdl);
    }
    FreeBufferInternal();
    m_Adapter->ReleaseStreamLock();
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::AllocateBufferWithNotification(
    _In_  ULONG                NotificationCount,
    _In_  ULONG                RequestedSize,
    _Out_ PMDL*                AudioBufferMdl,
    _Out_ ULONG*               ActualSize,
    _Out_ ULONG*               OffsetFromFirstPage,
    _Out_ MEMORY_CACHING_TYPE* CacheType
)
{
    PAGED_CODE();

    if (NotificationCount == 0UL) {
        return STATUS_INVALID_PARAMETER;
    }

    return AllocateBufferInternal(
        NotificationCount,
        RequestedSize,
        AudioBufferMdl,
        ActualSize,
        OffsetFromFirstPage,
        CacheType
    );
}

STDMETHODIMP_(VOID)
CMiniportWaveRTStream::FreeBufferWithNotification(
    _In_opt_ PMDL  AudioBufferMdl,
    _In_     ULONG BufferSize
)
{
    PAGED_CODE();
    FreeAudioBuffer(AudioBufferMdl, BufferSize);
}

#pragma code_seg()

STDMETHODIMP_(VOID)
CMiniportWaveRTStream::GetHWLatency(
    _Out_ KSRTAUDIO_HWLATENCY* hwLatency
)
{
    if (hwLatency == NULL) {
        return;
    }

    /* Report 1 ms equivalent FIFO so 10 ms Shared & 3 ms RAW pass buffer-size checks */
    hwLatency->FifoSize     = (m_SampleRateHz / 1000UL) * m_FrameStrideBytes;
    hwLatency->ChipsetDelay = 0UL;
    hwLatency->CodecDelay   = 0UL;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::GetPositionRegister(
    _Out_ KSRTAUDIO_HWREGISTER* Register
)
{
    UNREFERENCED_PARAMETER(Register);
    return STATUS_NOT_SUPPORTED;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::GetClockRegister(
    _Out_ KSRTAUDIO_HWREGISTER* Register
)
{
    UNREFERENCED_PARAMETER(Register);
    return STATUS_NOT_SUPPORTED;
}

static __forceinline VOID
ZeroPairU64NoXmm(
    _Out_writes_bytes_(16) PVOID Dst
)
{
    volatile UINT64* p = reinterpret_cast<volatile UINT64*>(Dst);
    p[0] = 0ULL;
    p[1] = 0ULL;
}

#ifndef DBG
#pragma optimize("t", on)
#endif
_Use_decl_annotations_
__declspec(noinline)
NTSTATUS
CMiniportWaveRTStream::QueryBusPositionFast(
    PNUDDC_KS_POSITION OutPos
) const
{
    if (m_StreamHandle == NULL || ReadAcquire(m_pDeviceRemoved) != 0L) {
        return STATUS_DEVICE_REMOVED;
    }

    NTSTATUS status = m_BusGetPosition(m_BusContext, m_StreamHandle, OutPos);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (OutPos->HardwarePresent == 0U) {
        return STATUS_DEVICE_REMOVED;
    }
    if (ReadAcquire(&m_ResumeFailed) != 0L ||
        (OutPos->StreamError != 0U && ReadAcquire(&m_RunningForPoll) != 0L)) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    return STATUS_SUCCESS;
}

__declspec(safebuffers)
STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::GetPosition(
    _Out_ PKSAUDIO_POSITION Position
)
{
    C_ASSERT(sizeof(KSAUDIO_POSITION) == 16U);

    if (Position == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    NUDDC_KS_POSITION ksPos;
    NTSTATUS status = QueryBusPositionFast(&ksPos);
    if (!NT_SUCCESS(status)) {
        ZeroPairU64NoXmm(Position);
        return status;
    }

    /* Exact non-interpolated DMA-completed PlayOffset & DMA-submitted WriteOffset */
    Position->PlayOffset  = ksPos.PlayByteOffset;
    Position->WriteOffset = ksPos.WriteByteOffset;
    return STATUS_SUCCESS;
}
#ifndef DBG
#pragma optimize("", on)
#endif

#pragma code_seg("PAGE")

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::SetFormat(
    _In_ PKSDATAFORMAT DataFormat
)
{
    PAGED_CODE();

    if (DataFormat == NULL || m_Miniport == NULL || m_Adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    ULONG rateHz        = 0UL;
    ULONG containerBits = 0UL;
    ULONG validBits     = 0UL;
    NTSTATUS status = m_Miniport->ValidateDataFormat(DataFormat, &rateHz, &containerBits, &validBits);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    const ULONG newStride = (containerBits / 8UL) * NUDDC_CHANNELS;

    m_Adapter->AcquireStreamLock();
    if (m_State == KSSTATE_RUN ||
        (m_BufferAttached &&
         (rateHz != m_SampleRateHz ||
          newStride != m_FrameStrideBytes ||
          validBits != m_ValidBitsPerSample))) {
        m_Adapter->ReleaseStreamLock();
        return STATUS_INVALID_DEVICE_STATE;
    }
    m_SampleRateHz           = rateHz;
    m_FrameStrideBytes       = newStride;
    m_ValidBitsPerSample     = validBits;
    m_Adapter->ReleaseStreamLock();
    return STATUS_SUCCESS;
}

__declspec(safebuffers)
STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::SetState(
    _In_ KSSTATE State
)
{
    PAGED_CODE();

    if (m_Adapter == NULL || m_StreamHandle == NULL) {
        return STATUS_DEVICE_REMOVED;
    }

    NTSTATUS status = STATUS_SUCCESS;
    m_Adapter->AcquireStreamLock();

    switch (State) {
    case KSSTATE_RUN:
        if (m_State == KSSTATE_RUN && !m_SuspendedForPower) {
            if (!m_Adapter->IsDeviceRemoved() && m_BusGetPosition != NULL) {
                NUDDC_KS_POSITION curPos;
                NTSTATUS posStatus = m_BusGetPosition(m_BusContext, m_StreamHandle, &curPos);
                if (NT_SUCCESS(posStatus) &&
                    curPos.HardwarePresent != 0U &&
                    curPos.StreamError == 0U &&
                    curPos.IsRunning != 0U) {
                    WriteRelease(&m_ResumeFailed, 0L);
                    m_RunFailedSinceStop = FALSE;
                    break;
                }
            }
        }
        WriteRelease(&m_RunningForPoll, 0L);
        if (m_Adapter->IsDeviceRemoved()) {
            m_State              = KSSTATE_STOP;
            m_SuspendedForPower  = FALSE;
            m_RunFailedSinceStop = TRUE;
            status               = STATUS_DEVICE_REMOVED;
            break;
        }
        if (!m_BufferAttached) {
            if (m_State == KSSTATE_RUN) {
                m_State             = KSSTATE_STOP;
                m_SuspendedForPower = FALSE;
            }
            m_RunFailedSinceStop = TRUE;
            status               = STATUS_INVALID_DEVICE_STATE;
            break;
        }
        if (!m_Adapter->IsInD0()) {
            /* Deferred start until D0 resume */
            WriteRelease(&m_ResumeFailed, 0L);
            m_RunFailedSinceStop = FALSE;
            m_State              = KSSTATE_RUN;
            m_SuspendedForPower  = TRUE;
            break;
        }
        status = m_Adapter->StartWaveRtStream(
            m_StreamHandle,
            m_SampleRateHz,
            m_ValidBitsPerSample
        );
        if (NT_SUCCESS(status)) {
            WriteRelease(&m_ResumeFailed, 0L);
            m_RunFailedSinceStop = FALSE;
            m_State              = KSSTATE_RUN;
            m_SuspendedForPower  = FALSE;
            WriteRelease(&m_RunningForPoll, 1L);
        } else {
            m_RunFailedSinceStop = TRUE;
            if (m_State == KSSTATE_RUN) {
                /* Keep KSSTATE_PAUSE (matching OnPowerResumeLocked) so shouldReset remains TRUE for a subsequent SetState(KSSTATE_STOP) position/buffer reset. */
                m_State             = KSSTATE_PAUSE;
                m_SuspendedForPower = FALSE;
            }
        }
        break;

    case KSSTATE_PAUSE:
    case KSSTATE_ACQUIRE:
        WriteRelease(&m_RunningForPoll, 0L);
        WriteRelease(&m_ResumeFailed, 0L);
        if (m_State == KSSTATE_RUN) {
            if (!m_SuspendedForPower) {
                /* Immediately stop URBs & release ActiveStreamOwner = NONE, preserving position */
                m_Adapter->StopWaveRtStream(m_StreamHandle, FALSE);
            }
            m_SuspendedForPower = FALSE;
        }
        m_State = State;
        break;

    case KSSTATE_STOP: {
        /*
         * Always stop URBs and release ActiveStreamOwner = NONE. Reset positions/packets
         * and zero stale PCM tail on any active/paused->STOP transition OR after a failed
         * STOP->RUN attempt (m_RunFailedSinceStop), while preserving normal redundant
         * STOP->STOP idempotency so pre-filled audio and pre-RUN SetWritePacket state
         * written between Reset() and Start() are never wiped.
         */
        const BOOLEAN shouldReset = (m_State != KSSTATE_STOP || m_RunFailedSinceStop) ? TRUE : FALSE;
        WriteRelease(&m_RunningForPoll, 0L);
        WriteRelease(&m_ResumeFailed, 0L);
        m_Adapter->StopWaveRtStream(m_StreamHandle, shouldReset);
        if (shouldReset && m_KernelVa != NULL && m_AllocBytes > 0) {
            RtlZeroMemory(m_KernelVa, m_AllocBytes);
        }
        m_RunFailedSinceStop = FALSE;
        m_SuspendedForPower  = FALSE;
        m_State              = KSSTATE_STOP;
        break;
    }

    default:
        status = STATUS_INVALID_PARAMETER;
        break;
    }

    m_Adapter->ReleaseStreamLock();
    return status;
}

#pragma code_seg()

_Use_decl_annotations_
VOID
CMiniportWaveRTStream::TrackLocalNotifyEvent(
    PKEVENT NotificationEvent
)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_EventLock, &oldIrql);
    for (ULONG i = 0UL; i < m_NotifyEventCount && i < NUDDC_KS_MAX_NOTIFY_EVENTS; ++i) {
        if (m_NotifyEvents[i] == NotificationEvent) {
            KeReleaseSpinLock(&m_EventLock, oldIrql);
            return;
        }
    }
    if (m_NotifyEventCount < NUDDC_KS_MAX_NOTIFY_EVENTS) {
        ObReferenceObject(NotificationEvent);
        m_NotifyEvents[m_NotifyEventCount++] = NotificationEvent;
    }
    KeReleaseSpinLock(&m_EventLock, oldIrql);
}

_Use_decl_annotations_
VOID
CMiniportWaveRTStream::UntrackLocalNotifyEvent(
    PKEVENT NotificationEvent
)
{
    PKEVENT removed = NULL;
    KIRQL   oldIrql;

    KeAcquireSpinLock(&m_EventLock, &oldIrql);
    for (ULONG i = 0UL; i < m_NotifyEventCount && i < NUDDC_KS_MAX_NOTIFY_EVENTS; ++i) {
        if (m_NotifyEvents[i] == NotificationEvent) {
            removed = m_NotifyEvents[i];
            m_NotifyEventCount--;
            m_NotifyEvents[i] = m_NotifyEvents[m_NotifyEventCount];
            m_NotifyEvents[m_NotifyEventCount] = NULL;
            break;
        }
    }
    KeReleaseSpinLock(&m_EventLock, oldIrql);

    if (removed != NULL) {
        ObDereferenceObjectDeferDelete(removed);
    }
}

_Use_decl_annotations_
__declspec(safebuffers)
VOID
CMiniportWaveRTStream::ProcessLocalNotifyEvents(
    BOOLEAN SignalAndKeep
)
{
    PKEVENT events[NUDDC_KS_MAX_NOTIFY_EVENTS];
    ULONG   count = 0UL;
    KIRQL   oldIrql;

    KeAcquireSpinLock(&m_EventLock, &oldIrql);
    for (ULONG i = 0UL; i < m_NotifyEventCount && i < NUDDC_KS_MAX_NOTIFY_EVENTS; ++i) {
        PKEVENT ev = m_NotifyEvents[i];
        if (ev != NULL) {
            if (SignalAndKeep) {
                ObReferenceObject(ev);
            } else {
                m_NotifyEvents[i] = NULL;
            }
            events[count++] = ev;
        }
    }
    if (!SignalAndKeep) {
        m_NotifyEventCount = 0UL;
    }
    KeReleaseSpinLock(&m_EventLock, oldIrql);

    for (ULONG i = 0UL; i < count; ++i) {
        if (SignalAndKeep) {
            KeSetEvent(events[i], IO_NO_INCREMENT, FALSE);
        }
        ObDereferenceObjectDeferDelete(events[i]);
    }
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::RegisterNotificationEvent(
    _In_ PKEVENT NotificationEvent
)
{
    if (NotificationEvent == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (m_Adapter == NULL || m_StreamHandle == NULL) {
        return STATUS_DEVICE_REMOVED;
    }
    NTSTATUS status = m_Adapter->RegisterNotifyEvent(m_StreamHandle, NotificationEvent);
    if (NT_SUCCESS(status)) {
        TrackLocalNotifyEvent(NotificationEvent);
    }
    return status;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::UnregisterNotificationEvent(
    _In_ PKEVENT NotificationEvent
)
{
    if (NotificationEvent == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    UntrackLocalNotifyEvent(NotificationEvent);
    if (m_Adapter == NULL || m_StreamHandle == NULL) {
        return STATUS_SUCCESS;
    }
    return m_Adapter->UnregisterNotifyEvent(m_StreamHandle, NotificationEvent);
}

#ifndef DBG
#pragma optimize("t", on)
#endif
STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::SetWritePacket(
    _In_ ULONG PacketNumber,
    _In_ DWORD Flags,
    _In_ ULONG EosPacketLength
)
{
    if (m_StreamHandle == NULL || ReadAcquire(m_pDeviceRemoved) != 0L) {
        return STATUS_DEVICE_REMOVED;
    }
    if (ReadAcquire(&m_ResumeFailed) != 0L) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    const ULONG busFlags = ((Flags & KSSTREAM_HEADER_OPTIONSF_ENDOFSTREAM) != 0UL)
                           ? NUDDC_KS_WRITE_PKT_FLAG_EOS
                           : 0UL;

    return m_BusSetWritePacket(
        m_BusContext,
        m_StreamHandle,
        PacketNumber,
        busFlags,
        EosPacketLength
    );
}

__declspec(safebuffers)
STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::GetOutputStreamPresentationPosition(
    _Out_ KSAUDIO_PRESENTATION_POSITION* pPresentationPosition
)
{
    C_ASSERT(sizeof(KSAUDIO_PRESENTATION_POSITION) == 16U);

    if (pPresentationPosition == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    NUDDC_KS_POSITION ksPos;
    NTSTATUS status = QueryBusPositionFast(&ksPos);
    if (!NT_SUCCESS(status)) {
        ZeroPairU64NoXmm(pPresentationPosition);
        return status;
    }

    pPresentationPosition->u64PositionInBlocks = ksPos.CompletedFrames;
    if (ksPos.LastCompletedQpcTicks != 0ULL) {
        pPresentationPosition->u64QPCPosition = ksPos.LastCompletedQpcTicks;
    } else {
        LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
        pPresentationPosition->u64QPCPosition = static_cast<UINT64>(now.QuadPart);
    }
    return STATUS_SUCCESS;
}

__declspec(safebuffers)
STDMETHODIMP_(NTSTATUS)
CMiniportWaveRTStream::GetPacketCount(
    _Out_ ULONG* pPacketCount
)
{
    if (pPacketCount == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    NUDDC_KS_POSITION ksPos;
    NTSTATUS status = QueryBusPositionFast(&ksPos);
    if (!NT_SUCCESS(status)) {
        *pPacketCount = 0UL;
        return status;
    }

    *pPacketCount = static_cast<ULONG>(ksPos.CompletedPackets);
    return STATUS_SUCCESS;
}
#ifndef DBG
#pragma optimize("", on)
#endif
