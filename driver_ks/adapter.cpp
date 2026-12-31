/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * adapter.cpp - WDM PortCls WaveRT adapter driver entry, PnP/Power lifecycle,
 * parent KMDF bus interface query, PacketSize_Constraints2 registration, and
 * kernel C++ pool allocators for nuddc_ks.sys.
 *
 * Target: Windows 10 2004-22H2 (NTDDI_WIN10_VB / Build 19045), x64, /kernel /W4 /WX.
 */
#define INITGUID
#include "precomp.h"
#include "minwavert.h"
#include "minwavertstream.h"
#include "mintopo.h"

#ifndef LOCALE_NEUTRAL
#define LOCALE_NEUTRAL 0x00000000UL
#endif

/* Subdevice capacity passed to PcAddAdapterDevice (Wave + Topology + margin) */
#define NUDDC_KS_MAX_SUBDEVICES 4UL

/* Contiguous layout for DEVPKEY_KsAudio_PacketSize_Constraints2 (2 processing modes) */
struct NUDDC_WAVERT_PACKETSIZE_CONSTRAINTS {
    KSAUDIO_PACKETSIZE_CONSTRAINTS2              TransportConstraints;
    KSAUDIO_PACKETSIZE_PROCESSINGMODE_CONSTRAINT ExtraModeConstraint;
};

C_ASSERT(
    FIELD_OFFSET(NUDDC_WAVERT_PACKETSIZE_CONSTRAINTS, ExtraModeConstraint) ==
    FIELD_OFFSET(KSAUDIO_PACKETSIZE_CONSTRAINTS2, ProcessingModeConstraints) +
    sizeof(KSAUDIO_PACKETSIZE_PROCESSINGMODE_CONSTRAINT)
);

class CAdapterCommon;

/* Custom FDO extension appended strictly AFTER PORT_CLASS_DEVICE_EXTENSION_SIZE */
struct NUDDC_KS_DEVICE_EXT {
    CAdapterCommon* Adapter;
    PUNKNOWN        UnknownWave;            /* Referenced "Wave" subdevice (PPORT / IUnknown) */
    PUNKNOWN        UnknownTopology;        /* Referenced "Topology" subdevice (PPORT / IUnknown) */
    BOOLEAN         PowerMgmtRegistered;    /* TRUE while PcRegisterAdapterPowerManagement is active */
    BOOLEAN         PhysicalConnRegistered; /* TRUE while Wave->Topology physical connection is active */
    BOOLEAN         WaveSubdevRegistered;   /* TRUE while L"Wave" subdevice is registered */
    BOOLEAN         TopoSubdevRegistered;   /* TRUE while L"Topology" subdevice is registered */
};

static __forceinline NUDDC_KS_DEVICE_EXT*
GetNuddcDeviceExt(
    _In_ PDEVICE_OBJECT DeviceObject
)
{
    return reinterpret_cast<NUDDC_KS_DEVICE_EXT*>(
        reinterpret_cast<PUCHAR>(DeviceObject->DeviceExtension) + PORT_CLASS_DEVICE_EXTENSION_SIZE
    );
}

/* =========================================================================
 * Non-inline C++ kernel pool allocators (ExAllocatePool2 / ExFreePool)
 * ========================================================================= */

void* __cdecl
operator new(
    _In_ size_t     Size,
    _In_ POOL_FLAGS PoolFlags,
    _In_ ULONG      Tag
)
{
    return ExAllocatePool2(PoolFlags, (Size > 0) ? Size : 1, Tag);
}

/*
 * Note: unsized `void __cdecl operator delete(void*)` is already defined in
 * WDK stdunk.lib(stdunk.obj) as `if (Ptr != NULL) ExFreePool(Ptr);`.
 * Define only the C++14 sized delete and placement delete overloads here.
 */

void __cdecl
operator delete(
    _In_opt_ void*  Ptr,
    _In_     size_t Size
) noexcept
{
    UNREFERENCED_PARAMETER(Size);
    if (Ptr != NULL) {
        ExFreePool(Ptr);
    }
}

void __cdecl
operator delete(
    _In_opt_ void*      Ptr,
    _In_     POOL_FLAGS PoolFlags,
    _In_     ULONG      Tag
) noexcept
{
    UNREFERENCED_PARAMETER(PoolFlags);
    if (Ptr != NULL) {
        ExFreePoolWithTag(Ptr, Tag);
    }
}

/* =========================================================================
 * Shared PAGE scalar zero-fill & KS BasicSupport property helpers
 * ========================================================================= */

#pragma code_seg("PAGE")

/*
 * Pure scalar PAGE-resident zero-fill using volatile stores so MSVC loop-idiom
 * recognition never emits `call memset` (which would otherwise link ~660 B /
 * 22 XMM CRT memset + __cpu_features_init into non-paged .text).
 */
_Use_decl_annotations_
__declspec(noinline)
VOID
NuddcKsZeroMemScalar(
    PVOID  Dst,
    SIZE_T Bytes
)
{
    PAGED_CODE();

    if (Dst == NULL || Bytes == 0) {
        return;
    }

    UCHAR* p   = static_cast<UCHAR*>(Dst);
    SIZE_T rem = Bytes;

    while (rem > 0 && (reinterpret_cast<ULONG_PTR>(p) & (sizeof(ULONG_PTR) - 1)) != 0) {
        *static_cast<volatile UCHAR*>(p) = 0U;
        ++p;
        --rem;
    }

    while (rem >= sizeof(ULONG_PTR)) {
        *reinterpret_cast<volatile ULONG_PTR*>(p) = 0U;
        p += sizeof(ULONG_PTR);
        rem -= sizeof(ULONG_PTR);
    }

    while (rem > 0) {
        *static_cast<volatile UCHAR*>(p) = 0U;
        ++p;
        --rem;
    }
}

_Use_decl_annotations_
NTSTATUS
NuddcQueryInterfaceTable(
    const NUDDC_QI_ENTRY* Table,
    ULONG                 Count,
    REFIID                Interface,
    PVOID*                Object
)
{
    PAGED_CODE();

    if (Object == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    for (ULONG i = 0UL; i < Count; ++i) {
        if (IsEqualGUIDAligned(Interface, *Table[i].Iid)) {
            *Object = Table[i].InterfacePtr;
            static_cast<PUNKNOWN>(*Object)->AddRef();
            return STATUS_SUCCESS;
        }
    }

    *Object = NULL;
    return STATUS_NOINTERFACE;
}

_Use_decl_annotations_
VOID
NuddcReleaseUnknown(
    PUNKNOWN* Ptr
)
{
    PAGED_CODE();

    if (*Ptr != NULL) {
        (*Ptr)->Release();
        *Ptr = NULL;
    }
}

_Use_decl_annotations_
NTSTATUS
NuddcPropertyHandlerBasicSupport(
    PPCPROPERTY_REQUEST PropertyRequest,
    ULONG               AccessFlags,
    ULONG               PropTypeId
)
{
    PAGED_CODE();

    if (PropertyRequest == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    if (PropertyRequest->ValueSize >= sizeof(KSPROPERTY_DESCRIPTION)) {
        if (PropertyRequest->Value == NULL) {
            return STATUS_INVALID_PARAMETER;
        }
        PKSPROPERTY_DESCRIPTION propDesc =
            reinterpret_cast<PKSPROPERTY_DESCRIPTION>(PropertyRequest->Value);
        propDesc->AccessFlags      = AccessFlags;
        propDesc->DescriptionSize  = sizeof(KSPROPERTY_DESCRIPTION);
        propDesc->PropTypeSet.Set  = KSPROPTYPESETID_General;
        propDesc->PropTypeSet.Id   = PropTypeId;
        propDesc->PropTypeSet.Flags = 0UL;
        propDesc->MembersListCount = 0UL;
        propDesc->Reserved         = 0UL;
        PropertyRequest->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
        return STATUS_SUCCESS;
    }

    if (PropertyRequest->ValueSize >= sizeof(ULONG)) {
        if (PropertyRequest->Value == NULL) {
            return STATUS_INVALID_PARAMETER;
        }
        *reinterpret_cast<PULONG>(PropertyRequest->Value) = AccessFlags;
        PropertyRequest->ValueSize = sizeof(ULONG);
        return STATUS_SUCCESS;
    }

    if (PropertyRequest->ValueSize == 0UL) {
        PropertyRequest->ValueSize = sizeof(KSPROPERTY_DESCRIPTION);
        return STATUS_BUFFER_OVERFLOW;
    }

    return STATUS_BUFFER_TOO_SMALL;
}

/* =========================================================================
 * Synchronous IRP_MN_QUERY_INTERFACE to parent KMDF child PDO
 * ========================================================================= */

#pragma code_seg()

static IO_COMPLETION_ROUTINE NuddcQueryInterfaceCompletion;

_Use_decl_annotations_
static NTSTATUS
NuddcQueryInterfaceCompletion(
    PDEVICE_OBJECT DeviceObject,
    PIRP           Irp,
    PVOID          Context
)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    if (Context != NULL) {
        KeSetEvent(reinterpret_cast<PKEVENT>(Context), IO_NO_INCREMENT, FALSE);
    }
    return STATUS_MORE_PROCESSING_REQUIRED;
}

#pragma code_seg("PAGE")

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
QueryParentKsBusInterface(
    _In_  PDEVICE_OBJECT          PhysicalDeviceObject,
    _Out_ PNUDDC_KS_BUS_INTERFACE OutInterface
)
{
    PAGED_CODE();

    NuddcKsZeroMemScalar(OutInterface, sizeof(*OutInterface));

    if (PhysicalDeviceObject == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    PIRP irp = IoAllocateIrp(PhysicalDeviceObject->StackSize, FALSE);
    if (irp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    KEVENT event;
    KeInitializeEvent(&event, NotificationEvent, FALSE);

    /* Mandatory default PnP status prior to IoCallDriver (Driver Verifier rule) */
    irp->IoStatus.Status      = STATUS_NOT_SUPPORTED;
    irp->IoStatus.Information = 0;

    PIO_STACK_LOCATION irpSp = IoGetNextIrpStackLocation(irp);
    irpSp->MajorFunction = IRP_MJ_PNP;
    irpSp->MinorFunction = IRP_MN_QUERY_INTERFACE;
    irpSp->Parameters.QueryInterface.InterfaceType         = &GUID_NUDDC_KS_BUS_INTERFACE;
    irpSp->Parameters.QueryInterface.Size                  = static_cast<USHORT>(sizeof(NUDDC_KS_BUS_INTERFACE));
    irpSp->Parameters.QueryInterface.Version               = static_cast<USHORT>(NUDDC_KS_BUS_INTERFACE_VERSION);
    irpSp->Parameters.QueryInterface.Interface             = reinterpret_cast<PINTERFACE>(OutInterface);
    irpSp->Parameters.QueryInterface.InterfaceSpecificData = NULL;

    IoSetCompletionRoutine(
        irp,
        NuddcQueryInterfaceCompletion,
        &event,
        TRUE,
        TRUE,
        TRUE
    );

    NTSTATUS status = IoCallDriver(PhysicalDeviceObject, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = irp->IoStatus.Status;
    }

    IoFreeIrp(irp);

    if (!NT_SUCCESS(status)) {
        NUDDC_KS_LOG_ERR("IRP_MN_QUERY_INTERFACE(GUID_NUDDC_KS_BUS_INTERFACE) failed: 0x%08X", status);
        NuddcKsZeroMemScalar(OutInterface, sizeof(*OutInterface));
        return status;
    }

    /* Validate interface header and all 13 contiguous required parent callbacks */
    C_ASSERT(NUDDC_KS_BUS_INTERFACE_VERSION == 2U);
    C_ASSERT(NUDDC_KS_BUS_INTERFACE_CALLBACK_COUNT == 13U);
    C_ASSERT(sizeof(NUDDC_KS_BUS_INTERFACE) ==
             FIELD_OFFSET(NUDDC_KS_BUS_INTERFACE, QueryCaps) +
             (NUDDC_KS_BUS_INTERFACE_CALLBACK_COUNT * sizeof(PVOID)));
    C_ASSERT(FIELD_OFFSET(NUDDC_KS_BUS_INTERFACE, SignalNotifyEvents) ==
             FIELD_OFFSET(NUDDC_KS_BUS_INTERFACE, QueryCaps) + (12U * sizeof(PVOID)));
    BOOLEAN callbacksValid = (
        OutInterface->InterfaceHeader.Size >= sizeof(NUDDC_KS_BUS_INTERFACE) &&
        OutInterface->InterfaceHeader.Version == NUDDC_KS_BUS_INTERFACE_VERSION &&
        OutInterface->InterfaceHeader.InterfaceDereference != NULL
    ) ? TRUE : FALSE;
    if (callbacksValid) {
        const PVOID* cbs = reinterpret_cast<const PVOID*>(&OutInterface->QueryCaps);
        for (ULONG i = 0UL; i < NUDDC_KS_BUS_INTERFACE_CALLBACK_COUNT; ++i) {
            if (cbs[i] == NULL) {
                callbacksValid = FALSE;
                break;
            }
        }
    }
    if (!callbacksValid) {
        NUDDC_KS_LOG_ERR("Parent KS bus interface incomplete (Size=%u Ver=%u)",
            (unsigned)OutInterface->InterfaceHeader.Size,
            (unsigned)OutInterface->InterfaceHeader.Version);
        if (OutInterface->InterfaceHeader.InterfaceDereference != NULL) {
            OutInterface->InterfaceHeader.InterfaceDereference(
                OutInterface->InterfaceHeader.Context);
        }
        NuddcKsZeroMemScalar(OutInterface, sizeof(*OutInterface));
        return STATUS_INVALID_DEVICE_STATE;
    }

    return STATUS_SUCCESS;
}

/* =========================================================================
 * DEVPKEY_KsAudio_PacketSize_Constraints2 registration (pre-PcRegisterSubdevice)
 * ========================================================================= */

_IRQL_requires_(PASSIVE_LEVEL)
static __forceinline NTSTATUS
RegisterWavePacketSizeConstraints(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject
)
{
    PAGED_CODE();

    UNICODE_STRING refWave;
    UNICODE_STRING symLink;
    RtlInitUnicodeString(&refWave, L"Wave");
    NuddcKsZeroMemScalar(&symLink, sizeof(symLink));

    NTSTATUS status = IoRegisterDeviceInterface(
        PhysicalDeviceObject,
        &KSCATEGORY_AUDIO,
        &refWave,
        &symLink
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_KS_LOG_ERR("IoRegisterDeviceInterface(KSCATEGORY_AUDIO, Wave) failed: 0x%08X", status);
        return status;
    }

    NUDDC_WAVERT_PACKETSIZE_CONSTRAINTS constraints;
    NuddcKsZeroMemScalar(&constraints, sizeof(constraints));

    /* 3 ms minimum period, 2-byte alignment (FILE_WORD_ALIGNMENT = 1 = gcd(4, 6, 8) covering
     * 16-bit, 24-bit packed, and 32-bit stereo frames including 44.1 kHz packets),
     * 2 MB maximum packet size, DEFAULT (10 ms) & RAW (3 ms) processing mode constraints. */
    constraints.TransportConstraints.MinPacketPeriodInHns         = 30000UL;
    constraints.TransportConstraints.PacketSizeFileAlignment      = FILE_WORD_ALIGNMENT;
    constraints.TransportConstraints.MaxPacketSizeInBytes         = 2UL * 1024UL * 1024UL;
    constraints.TransportConstraints.NumProcessingModeConstraints = 2UL;

    constraints.TransportConstraints.ProcessingModeConstraints[0].ProcessingMode =
        AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
    constraints.TransportConstraints.ProcessingModeConstraints[0].ProcessingPacketDurationInHns =
        100000UL; /* 10 ms */

    constraints.ExtraModeConstraint.ProcessingMode =
        AUDIO_SIGNALPROCESSINGMODE_RAW;
    constraints.ExtraModeConstraint.ProcessingPacketDurationInHns =
        30000UL; /* 3 ms */

    status = IoSetDeviceInterfacePropertyData(
        &symLink,
        &DEVPKEY_KsAudio_PacketSize_Constraints2,
        LOCALE_NEUTRAL,
        PLUGPLAY_PROPERTY_PERSISTENT,
        DEVPROP_TYPE_BINARY,
        sizeof(constraints),
        &constraints
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_KS_LOG_ERR("IoSetDeviceInterfacePropertyData(PacketSize_Constraints2) failed: 0x%08X",
            status);
    }

    RtlFreeUnicodeString(&symLink);
    return status;
}

/* =========================================================================
 * CAdapterCommon - Shared child adapter context & IAdapterPowerManagement
 * Keep class declaration in default NonPaged code_seg so DECLARE_STD_UNKNOWN()
 * inline QueryInterface/AddRef/Release and COM adjustor thunks stay NonPaged.
 * ========================================================================= */

#pragma code_seg()

class CAdapterCommon final
    : public INuddcKsAdapter
    , public IAdapterPowerManagement
    , public CUnknown
{
public:
    DECLARE_STD_UNKNOWN();

    explicit CAdapterCommon(_In_opt_ PUNKNOWN OuterUnknown);
    ~CAdapterCommon() override;

    _IRQL_requires_(PASSIVE_LEVEL)
    NTSTATUS Init(
        _In_ PDEVICE_OBJECT FunctionalDeviceObject,
        _In_ PDEVICE_OBJECT PhysicalDeviceObject
    );

    _IRQL_requires_(PASSIVE_LEVEL)
    VOID OnSurpriseRemoval();

    /* INuddcKsAdapter methods */
    STDMETHODIMP_(const NUDDC_KS_CAPS*) GetCaps() override;
    STDMETHODIMP_(BOOLEAN) IsDeviceRemoved() override;
    STDMETHODIMP_(BOOLEAN) IsInD0() override;
    STDMETHODIMP_(NTSTATUS) GetFastBusHandles(_Out_ NUDDC_KS_FAST_BUS_HANDLES* OutHandles) override;

    STDMETHODIMP_(VOID) AcquireStreamLock() override;
    STDMETHODIMP_(VOID) ReleaseStreamLock() override;
    STDMETHODIMP_(VOID) RegisterActiveStream(_In_ CMiniportWaveRTStream* Stream) override;
    STDMETHODIMP_(VOID) UnregisterActiveStream(_In_ CMiniportWaveRTStream* Stream) override;

    STDMETHODIMP_(NTSTATUS) OpenWaveRtStream(_Out_ PVOID* OutStreamHandle) override;
    STDMETHODIMP_(NTSTATUS) AttachWaveRtBuffer(_In_ PVOID StreamHandle, _In_ const NUDDC_KS_BUFFER_DESC* BufferDesc) override;
    STDMETHODIMP_(VOID) DetachWaveRtBuffer(_In_ PVOID StreamHandle) override;
    STDMETHODIMP_(NTSTATUS) RegisterNotifyEvent(_In_ PVOID StreamHandle, _In_ PKEVENT NotificationEvent) override;
    STDMETHODIMP_(NTSTATUS) UnregisterNotifyEvent(_In_ PVOID StreamHandle, _In_ PKEVENT NotificationEvent) override;
    STDMETHODIMP_(NTSTATUS) StartWaveRtStream(_In_ PVOID StreamHandle, _In_ uint32_t SampleRateHz, _In_ uint32_t ValidBitsPerSample) override;
    STDMETHODIMP_(VOID) StopWaveRtStream(_In_ PVOID StreamHandle, _In_ BOOLEAN ResetPosition) override;
    STDMETHODIMP_(VOID) CloseWaveRtStream(_In_ PVOID StreamHandle) override;
    STDMETHODIMP_(VOID) SignalNotifyEvents(_In_ PVOID StreamHandle) override;

    /* IAdapterPowerManagement methods */
    STDMETHODIMP_(void) PowerChangeState(_In_ POWER_STATE NewState) override;
    STDMETHODIMP_(NTSTATUS) QueryPowerChangeState(_In_ POWER_STATE NewStateQuery) override;
    STDMETHODIMP_(NTSTATUS) QueryDeviceCapabilities(_In_ PDEVICE_CAPABILITIES PowerDeviceCaps) override;

private:
    NUDDC_KS_BUS_INTERFACE m_Bus;
    BOOLEAN                m_HasBusInterface;
    NUDDC_KS_CAPS          m_Caps;

    volatile LONG          m_DeviceRemoved;
    volatile LONG          m_ChildDetached;
    volatile LONG          m_PowerState; /* DEVICE_POWER_STATE */

    KMUTEX                 m_StreamLock;
    CMiniportWaveRTStream* m_ActiveStream;
};

#pragma code_seg("PAGE")

CAdapterCommon::CAdapterCommon(
    _In_opt_ PUNKNOWN OuterUnknown
)
    : CUnknown(OuterUnknown)
    , m_HasBusInterface(FALSE)
    , m_DeviceRemoved(0L)
    , m_ChildDetached(0L)
    , m_PowerState(static_cast<LONG>(PowerDeviceD0))
    , m_ActiveStream(NULL)
{
    PAGED_CODE();
    NuddcKsZeroMemScalar(&m_Bus, sizeof(m_Bus));
    NuddcKsZeroMemScalar(&m_Caps, sizeof(m_Caps));
    KeInitializeMutex(&m_StreamLock, 0UL);
}

CAdapterCommon::~CAdapterCommon()
{
    PAGED_CODE();

    if (m_HasBusInterface) {
        if (InterlockedExchange(&m_ChildDetached, 1L) == 0L) {
            m_Bus.NotifyChildDetaching(m_Bus.InterfaceHeader.Context);
        }
        m_Bus.InterfaceHeader.InterfaceDereference(m_Bus.InterfaceHeader.Context);
        m_HasBusInterface = FALSE;
        NuddcKsZeroMemScalar(&m_Bus, sizeof(m_Bus));
    }
}

STDMETHODIMP
CAdapterCommon::NonDelegatingQueryInterface(
    _In_         REFIID Interface,
    _COM_Outptr_ PVOID* Object
)
{
    PAGED_CODE();

    const NUDDC_QI_ENTRY entries[3] = {
        { &IID_IUnknown,                static_cast<PUNKNOWN>(static_cast<PNUDDC_KS_ADAPTER>(this)) },
        { &IID_INuddcKsAdapter,         static_cast<PNUDDC_KS_ADAPTER>(this) },
        { &IID_IAdapterPowerManagement, static_cast<PADAPTERPOWERMANAGEMENT>(this) }
    };
    return NuddcQueryInterfaceTable(entries, ARRAYSIZE(entries), Interface, Object);
}

_Use_decl_annotations_
NTSTATUS
CAdapterCommon::Init(
    PDEVICE_OBJECT FunctionalDeviceObject,
    PDEVICE_OBJECT PhysicalDeviceObject
)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(FunctionalDeviceObject);

    NTSTATUS status = QueryParentKsBusInterface(PhysicalDeviceObject, &m_Bus);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    m_HasBusInterface = TRUE;

    status = m_Bus.QueryCaps(m_Bus.InterfaceHeader.Context, &m_Caps);
    if (!NT_SUCCESS(status)) {
        NUDDC_KS_LOG_ERR("Parent QueryCaps failed: 0x%08X", status);
        return status;
    }

    WriteRelease(&m_PowerState, static_cast<LONG>(PowerDeviceD0));

    NUDDC_KS_LOG_INFO("CAdapterCommon::Init OK: RatesMask=0x%08X Ch=%u Bits=%u Hw=%u D0=%u",
        m_Caps.SupportedRatesMask,
        m_Caps.Channels,
        m_Caps.ContainerBits,
        (unsigned)m_Caps.HardwarePresent,
        (unsigned)m_Caps.DeviceInD0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID
CAdapterCommon::OnSurpriseRemoval()
{
    PAGED_CODE();

    WriteRelease(&m_DeviceRemoved, 1L);

    if (m_HasBusInterface && InterlockedExchange(&m_ChildDetached, 1L) == 0L) {
        m_Bus.NotifyChildDetaching(m_Bus.InterfaceHeader.Context);
    }
}

STDMETHODIMP_(const NUDDC_KS_CAPS*)
CAdapterCommon::GetCaps()
{
    PAGED_CODE();
    return &m_Caps;
}

STDMETHODIMP_(BOOLEAN)
CAdapterCommon::IsDeviceRemoved()
{
    PAGED_CODE();
    return (ReadAcquire(&m_DeviceRemoved) != 0L) ? TRUE : FALSE;
}

STDMETHODIMP_(BOOLEAN)
CAdapterCommon::IsInD0()
{
    PAGED_CODE();
    return (ReadAcquire(&m_PowerState) == static_cast<LONG>(PowerDeviceD0)) ? TRUE : FALSE;
}

STDMETHODIMP_(NTSTATUS)
CAdapterCommon::GetFastBusHandles(
    _Out_ NUDDC_KS_FAST_BUS_HANDLES* OutHandles
)
{
    PAGED_CODE();

    if (OutHandles == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    NuddcKsZeroMemScalar(OutHandles, sizeof(*OutHandles));

    if (!m_HasBusInterface ||
        ReadAcquire(&m_DeviceRemoved) != 0L ||
        m_Bus.GetPosition == NULL ||
        m_Bus.SetWritePacket == NULL) {
        return STATUS_DEVICE_REMOVED;
    }

    OutHandles->BusContext        = m_Bus.InterfaceHeader.Context;
    OutHandles->GetPosition       = m_Bus.GetPosition;
    OutHandles->SetWritePacket    = m_Bus.SetWritePacket;
    OutHandles->DeviceRemovedFlag = &m_DeviceRemoved;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(VOID)
CAdapterCommon::AcquireStreamLock()
{
    PAGED_CODE();
    KeWaitForSingleObject(&m_StreamLock, Executive, KernelMode, FALSE, NULL);
}

STDMETHODIMP_(VOID)
CAdapterCommon::ReleaseStreamLock()
{
    PAGED_CODE();
    KeReleaseMutex(&m_StreamLock, FALSE);
}

STDMETHODIMP_(VOID)
CAdapterCommon::RegisterActiveStream(
    _In_ CMiniportWaveRTStream* Stream
)
{
    PAGED_CODE();
    CAdapterCommon::AcquireStreamLock();
    m_ActiveStream = Stream;
    CAdapterCommon::ReleaseStreamLock();
}

STDMETHODIMP_(VOID)
CAdapterCommon::UnregisterActiveStream(
    _In_ CMiniportWaveRTStream* Stream
)
{
    PAGED_CODE();
    CAdapterCommon::AcquireStreamLock();
    if (m_ActiveStream == Stream) {
        m_ActiveStream = NULL;
    }
    CAdapterCommon::ReleaseStreamLock();
}

STDMETHODIMP_(NTSTATUS)
CAdapterCommon::OpenWaveRtStream(
    _Out_ PVOID* OutStreamHandle
)
{
    PAGED_CODE();
    if (OutStreamHandle == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutStreamHandle = NULL;
    if (!m_HasBusInterface || ReadAcquire(&m_DeviceRemoved) != 0L) {
        return STATUS_DEVICE_REMOVED;
    }
    return m_Bus.OpenWaveRtStream(m_Bus.InterfaceHeader.Context, OutStreamHandle);
}

STDMETHODIMP_(NTSTATUS)
CAdapterCommon::AttachWaveRtBuffer(
    _In_ PVOID                       StreamHandle,
    _In_ const NUDDC_KS_BUFFER_DESC* BufferDesc
)
{
    PAGED_CODE();
    if (!m_HasBusInterface || ReadAcquire(&m_DeviceRemoved) != 0L) {
        return STATUS_DEVICE_REMOVED;
    }
    return m_Bus.AttachWaveRtBuffer(m_Bus.InterfaceHeader.Context, StreamHandle, BufferDesc);
}

STDMETHODIMP_(VOID)
CAdapterCommon::DetachWaveRtBuffer(
    _In_ PVOID StreamHandle
)
{
    PAGED_CODE();
    /* Always forward even after surprise removal so parent clears DmaMdl/KernelVa */
    if (m_HasBusInterface && StreamHandle != NULL) {
        m_Bus.DetachWaveRtBuffer(m_Bus.InterfaceHeader.Context, StreamHandle);
    }
}

#pragma code_seg()

STDMETHODIMP_(NTSTATUS)
CAdapterCommon::RegisterNotifyEvent(
    _In_ PVOID   StreamHandle,
    _In_ PKEVENT NotificationEvent
)
{
    if (!m_HasBusInterface || ReadAcquire(&m_DeviceRemoved) != 0L) {
        return STATUS_DEVICE_REMOVED;
    }
    return m_Bus.RegisterNotifyEvent(m_Bus.InterfaceHeader.Context, StreamHandle, NotificationEvent);
}

STDMETHODIMP_(NTSTATUS)
CAdapterCommon::UnregisterNotifyEvent(
    _In_ PVOID   StreamHandle,
    _In_ PKEVENT NotificationEvent
)
{
    /* Always forward even after surprise removal so parent dereferences PKEVENT */
    if (!m_HasBusInterface || StreamHandle == NULL) {
        return STATUS_SUCCESS;
    }
    return m_Bus.UnregisterNotifyEvent(m_Bus.InterfaceHeader.Context, StreamHandle, NotificationEvent);
}

#pragma code_seg("PAGE")

STDMETHODIMP_(NTSTATUS)
CAdapterCommon::StartWaveRtStream(
    _In_ PVOID    StreamHandle,
    _In_ uint32_t SampleRateHz,
    _In_ uint32_t ValidBitsPerSample
)
{
    PAGED_CODE();
    if (!m_HasBusInterface || ReadAcquire(&m_DeviceRemoved) != 0L) {
        return STATUS_DEVICE_REMOVED;
    }
    return m_Bus.StartWaveRtStream(
        m_Bus.InterfaceHeader.Context,
        StreamHandle,
        SampleRateHz,
        ValidBitsPerSample
    );
}

STDMETHODIMP_(VOID)
CAdapterCommon::StopWaveRtStream(
    _In_ PVOID   StreamHandle,
    _In_ BOOLEAN ResetPosition
)
{
    PAGED_CODE();
    if (m_HasBusInterface && StreamHandle != NULL) {
        m_Bus.StopWaveRtStream(m_Bus.InterfaceHeader.Context, StreamHandle, ResetPosition);
    }
}

STDMETHODIMP_(VOID)
CAdapterCommon::CloseWaveRtStream(
    _In_ PVOID StreamHandle
)
{
    PAGED_CODE();
    /* Always forward even after surprise removal so parent frees stream slot */
    if (m_HasBusInterface && StreamHandle != NULL) {
        m_Bus.CloseWaveRtStream(m_Bus.InterfaceHeader.Context, StreamHandle);
    }
}

STDMETHODIMP_(VOID)
CAdapterCommon::SignalNotifyEvents(
    _In_ PVOID StreamHandle
)
{
    PAGED_CODE();
    /* Always forward even after surprise removal so waiting WaveRT clients wake cleanly */
    if (m_HasBusInterface && StreamHandle != NULL && m_Bus.SignalNotifyEvents != NULL) {
        m_Bus.SignalNotifyEvents(m_Bus.InterfaceHeader.Context, StreamHandle);
    }
}

STDMETHODIMP_(void)
CAdapterCommon::PowerChangeState(
    _In_ POWER_STATE NewState
)
{
    PAGED_CODE();

    const DEVICE_POWER_STATE targetState = NewState.DeviceState;

    CAdapterCommon::AcquireStreamLock();
    const DEVICE_POWER_STATE prevState =
        static_cast<DEVICE_POWER_STATE>(ReadAcquire(&m_PowerState));
    if (targetState == prevState) {
        CAdapterCommon::ReleaseStreamLock();
        return;
    }

    WriteRelease(&m_PowerState, static_cast<LONG>(targetState));

    if (targetState != PowerDeviceD0) {
        /* Entering D3 (sleep/hibernate): stop active USB stream preserving position */
        if (m_ActiveStream != NULL) {
            m_ActiveStream->OnPowerSuspendLocked();
        }
    } else {
        /* Returning to D0: restart only if stream was running prior to D3 */
        if (m_ActiveStream != NULL && ReadAcquire(&m_DeviceRemoved) == 0L) {
            m_ActiveStream->OnPowerResumeLocked();
        }
    }

    CAdapterCommon::ReleaseStreamLock();
}

STDMETHODIMP_(NTSTATUS)
CAdapterCommon::QueryPowerChangeState(
    _In_ POWER_STATE NewStateQuery
)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(NewStateQuery);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CAdapterCommon::QueryDeviceCapabilities(
    _In_ PDEVICE_CAPABILITIES PowerDeviceCaps
)
{
    PAGED_CODE();
    if (PowerDeviceCaps == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

/* =========================================================================
 * PortCls StartDevice, AddDevice, PnP dispatch hook, and DriverEntry
 * ========================================================================= */

_IRQL_requires_(PASSIVE_LEVEL)
static __forceinline VOID
NuddcKsUnregisterPowerMgmt(
    _In_    PDEVICE_OBJECT       DeviceObject,
    _Inout_ NUDDC_KS_DEVICE_EXT* Ext
)
{
    PAGED_CODE();

    if (Ext->PowerMgmtRegistered) {
        Ext->PowerMgmtRegistered = FALSE;
        (void)PcUnregisterAdapterPowerManagement(DeviceObject);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static VOID
NuddcKsUnregisterSubdevices(
    _In_    PDEVICE_OBJECT       DeviceObject,
    _Inout_ NUDDC_KS_DEVICE_EXT* Ext
)
{
    PAGED_CODE();

    if (Ext->PhysicalConnRegistered &&
        Ext->UnknownWave != NULL &&
        Ext->UnknownTopology != NULL) {
        IUnregisterPhysicalConnection* unregConn = NULL;
        NTSTATUS status = Ext->UnknownWave->QueryInterface(
            IID_IUnregisterPhysicalConnection,
            reinterpret_cast<PVOID*>(&unregConn)
        );
        if (NT_SUCCESS(status) && unregConn != NULL) {
            status = unregConn->UnregisterPhysicalConnection(
                DeviceObject,
                Ext->UnknownWave,
                NUDDC_WAVE_PIN_BRIDGE_OUT,
                Ext->UnknownTopology,
                NUDDC_TOPO_PIN_WAVEOUT_IN
            );
            if (!NT_SUCCESS(status)) {
                NUDDC_KS_LOG_WARN("UnregisterPhysicalConnection failed: 0x%08X", status);
            }
            unregConn->Release();
        } else {
            NUDDC_KS_LOG_WARN("QI(IID_IUnregisterPhysicalConnection) failed: 0x%08X", status);
        }
    }
    Ext->PhysicalConnRegistered = FALSE;

    {
        PUNKNOWN  subdevs[2] = { Ext->UnknownTopology, Ext->UnknownWave };
        PBOOLEAN  flags[2]   = { &Ext->TopoSubdevRegistered, &Ext->WaveSubdevRegistered };
        for (ULONG i = 0UL; i < 2UL; ++i) {
            if (*flags[i] && subdevs[i] != NULL) {
                IUnregisterSubdevice* unregSubdev = NULL;
                NTSTATUS status = subdevs[i]->QueryInterface(
                    IID_IUnregisterSubdevice,
                    reinterpret_cast<PVOID*>(&unregSubdev)
                );
                if (NT_SUCCESS(status) && unregSubdev != NULL) {
                    status = unregSubdev->UnregisterSubdevice(DeviceObject, subdevs[i]);
                    if (!NT_SUCCESS(status)) {
                        NUDDC_KS_LOG_WARN("UnregisterSubdevice failed: 0x%08X", status);
                    }
                    unregSubdev->Release();
                } else {
                    NUDDC_KS_LOG_WARN("QI(IID_IUnregisterSubdevice) failed: 0x%08X", status);
                }
            }
            *flags[i] = FALSE;
        }
    }

    NuddcReleaseUnknown(&Ext->UnknownTopology);
    NuddcReleaseUnknown(&Ext->UnknownWave);
}

_IRQL_requires_(PASSIVE_LEVEL)
_Success_(return >= 0)
static __declspec(safebuffers) NTSTATUS
NuddcKsInitSubdevice(
    _In_                        PDEVICE_OBJECT DeviceObject,
    _In_                        PDEVICE_OBJECT Pdo,
    _In_                        PIRP           Irp,
    _In_                        BOOLEAN        IsWave,
    _In_                        PUNKNOWN       UnknownAdapter,
    _In_                        PRESOURCELIST  ResourceList,
    _Outptr_result_nullonfailure_ PPORT*       OutPort,
    _Outptr_result_nullonfailure_ PUNKNOWN*    ExtUnknownSlot,
    _Out_                       PBOOLEAN       ExtRegisteredFlag
)
{
    PAGED_CODE();

    *OutPort           = NULL;
    *ExtUnknownSlot    = NULL;
    *ExtRegisteredFlag = FALSE;
    PPORT    port      = NULL;
    PUNKNOWN miniport  = NULL;

    NTSTATUS status = PcNewPort(&port, IsWave ? CLSID_PortWaveRT : CLSID_PortTopology);
    if (!NT_SUCCESS(status)) {
        NUDDC_KS_LOG_ERR("PcNewPort failed: 0x%08X", status);
        goto Exit;
    }

    status = IsWave ? CreateMiniportWaveRT(&miniport, NULL)
                    : CreateMiniportTopology(&miniport, NULL);
    if (!NT_SUCCESS(status)) {
        NUDDC_KS_LOG_ERR("CreateMiniport failed: 0x%08X", status);
        goto Exit;
    }

    status = port->Init(DeviceObject, Irp, miniport, UnknownAdapter, ResourceList);
    if (!NT_SUCCESS(status)) {
        NUDDC_KS_LOG_ERR("Port::Init failed: 0x%08X", status);
        goto Exit;
    }

    if (IsWave) {
        /* Register DEVPKEY_KsAudio_PacketSize_Constraints2 immediately before PcRegisterSubdevice */
        status = RegisterWavePacketSizeConstraints(Pdo);
        if (!NT_SUCCESS(status)) {
            goto Exit;
        }
    }

    status = PcRegisterSubdevice(
        DeviceObject,
        const_cast<PWSTR>(IsWave ? L"Wave" : L"Topology"),
        port
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_KS_LOG_ERR("PcRegisterSubdevice failed: 0x%08X", status);
        goto Exit;
    }

    *ExtUnknownSlot = static_cast<PUNKNOWN>(port);
    (*ExtUnknownSlot)->AddRef();
    *ExtRegisteredFlag = TRUE;
    *OutPort = port;
    port = NULL;

Exit:
    NuddcReleaseUnknown(&miniport);
    NuddcReleaseUnknown(reinterpret_cast<PUNKNOWN*>(&port));
    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcKsStartDevice(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP           Irp,
    _In_ PRESOURCELIST  ResourceList
)
{
    PAGED_CODE();

    PDEVICE_OBJECT pdo                   = NULL;
    CAdapterCommon* adapter              = NULL;
    PPORT          portWave              = NULL;
    PPORT          portTopo              = NULL;
    PRESOURCELIST  effectiveResourceList = ResourceList;
    PRESOURCELIST  fallbackResourceList  = NULL;

    NTSTATUS status = PcGetPhysicalDeviceObject(DeviceObject, &pdo);
    if (!NT_SUCCESS(status) || pdo == NULL) {
        NUDDC_KS_LOG_ERR("PcGetPhysicalDeviceObject failed: 0x%08X", status);
        return NT_SUCCESS(status) ? STATUS_INVALID_DEVICE_STATE : status;
    }

    NUDDC_KS_DEVICE_EXT* ext = GetNuddcDeviceExt(DeviceObject);
    NuddcKsUnregisterSubdevices(DeviceObject, ext);
    NuddcKsUnregisterPowerMgmt(DeviceObject, ext);
    if (ext->Adapter != NULL) {
        CAdapterCommon* oldAdapter = ext->Adapter;
        ext->Adapter = NULL;
        oldAdapter->OnSurpriseRemoval();
        oldAdapter->Release();
    }

    adapter = new (POOL_FLAG_NON_PAGED, NUDDC_KS_TAG_OBJ) CAdapterCommon(NULL);
    if (adapter == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    adapter->AddRef();

    status = adapter->Init(DeviceObject, pdo);
    if (!NT_SUCCESS(status)) {
        goto Exit;
    }

    /* Register IAdapterPowerManagement for D3/D0 stream suspend/resume */
    status = PcRegisterAdapterPowerManagement(
        static_cast<PUNKNOWN>(static_cast<PADAPTERPOWERMANAGEMENT>(adapter)),
        DeviceObject
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_KS_LOG_ERR("PcRegisterAdapterPowerManagement failed: 0x%08X", status);
        goto Exit;
    }
    ext->PowerMgmtRegistered = TRUE;

    /* Defensive empty IResourceList fallback when virtual child PDO receives NULL ResourceList */
    if (effectiveResourceList == NULL) {
        CM_RESOURCE_LIST emptyCmList;
        NuddcKsZeroMemScalar(&emptyCmList, sizeof(emptyCmList));
        status = PcNewResourceList(
            &fallbackResourceList,
            NULL,
            NonPagedPoolNx,
            &emptyCmList,
            &emptyCmList
        );
        if (!NT_SUCCESS(status)) {
            NUDDC_KS_LOG_ERR("PcNewResourceList fallback failed: 0x%08X", status);
            goto Exit;
        }
        effectiveResourceList = fallbackResourceList;
    }

    {
        PUNKNOWN unkAdapter = static_cast<PUNKNOWN>(static_cast<PNUDDC_KS_ADAPTER>(adapter));

        /* 1. WaveRT port + miniport */
        status = NuddcKsInitSubdevice(
            DeviceObject,
            pdo,
            Irp,
            TRUE,
            unkAdapter,
            effectiveResourceList,
            &portWave,
            &ext->UnknownWave,
            &ext->WaveSubdevRegistered
        );
        if (!NT_SUCCESS(status)) {
            goto Exit;
        }

        /* 2. Topology port + miniport */
        status = NuddcKsInitSubdevice(
            DeviceObject,
            pdo,
            Irp,
            FALSE,
            unkAdapter,
            effectiveResourceList,
            &portTopo,
            &ext->UnknownTopology,
            &ext->TopoSubdevRegistered
        );
        if (!NT_SUCCESS(status)) {
            goto Exit;
        }
    }

    /* 3. Physical connection: Wave pin 1 (Bridge Out) -> Topology pin 0 (WaveOut In) */
    status = PcRegisterPhysicalConnection(
        DeviceObject,
        portWave,
        NUDDC_WAVE_PIN_BRIDGE_OUT,
        portTopo,
        NUDDC_TOPO_PIN_WAVEOUT_IN
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_KS_LOG_ERR("PcRegisterPhysicalConnection failed: 0x%08X", status);
        goto Exit;
    }
    ext->PhysicalConnRegistered = TRUE;

    /* Transfer owning adapter reference to FDO extension */
    ext->Adapter = adapter;
    adapter = NULL;

    NUDDC_KS_LOG_INFO("NuddcKsStartDevice succeeded (Wave + Topology registered)");

Exit:
    if (!NT_SUCCESS(status)) {
        NuddcKsUnregisterSubdevices(DeviceObject, ext);
        NuddcKsUnregisterPowerMgmt(DeviceObject, ext);
    }
    NuddcReleaseUnknown(reinterpret_cast<PUNKNOWN*>(&fallbackResourceList));
    NuddcReleaseUnknown(reinterpret_cast<PUNKNOWN*>(&portTopo));
    NuddcReleaseUnknown(reinterpret_cast<PUNKNOWN*>(&portWave));
    if (adapter != NULL) {
        adapter->Release();
    }
    return status;
}

static DRIVER_ADD_DEVICE NuddcKsAddDevice;

_Use_decl_annotations_
static NTSTATUS
NuddcKsAddDevice(
    PDRIVER_OBJECT DriverObject,
    PDEVICE_OBJECT PhysicalDeviceObject
)
{
    PAGED_CODE();

    return PcAddAdapterDevice(
        DriverObject,
        PhysicalDeviceObject,
        NuddcKsStartDevice,
        NUDDC_KS_MAX_SUBDEVICES,
        PORT_CLASS_DEVICE_EXTENSION_SIZE + sizeof(NUDDC_KS_DEVICE_EXT)
    );
}

_Dispatch_type_(IRP_MJ_PNP)
static DRIVER_DISPATCH NuddcKsPnpDispatch;

_Use_decl_annotations_
static NTSTATUS
NuddcKsPnpDispatch(
    PDEVICE_OBJECT DeviceObject,
    PIRP           Irp
)
{
    PAGED_CODE();

    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    NUDDC_KS_DEVICE_EXT* ext = GetNuddcDeviceExt(DeviceObject);

    switch (stack->MinorFunction) {
    case IRP_MN_QUERY_STOP_DEVICE:
        /*
         * Reject live PnP resource rebalance cleanly (standard WDK pattern for
         * PortCls audio drivers without IAdapterPnpManagement), preventing
         * STOP_DEVICE -> START_DEVICE subdevice collisions.
         */
        Irp->IoStatus.Status      = STATUS_UNSUCCESSFUL;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_UNSUCCESSFUL;

    case IRP_MN_SURPRISE_REMOVAL:
        /*
         * Notify parent to stop & drain all URBs immediately and wake waiting
         * WaveRT clients, while keeping WaveRT buffer & BusInterface alive until
         * portcls unmaps UserMode pages and invokes FreeBufferWithNotification.
         */
        if (ext->Adapter != NULL) {
            ext->Adapter->OnSurpriseRemoval();
        }
        return PcDispatchIrp(DeviceObject, Irp);

    case IRP_MN_STOP_DEVICE: {
        /*
         * Defensive full teardown if STOP_DEVICE is ever forced: unregister
         * physical connection, Topology & Wave subdevices, and power management
         * BEFORE PcDispatchIrp so a subsequent START_DEVICE cannot collide.
         */
        NuddcKsUnregisterSubdevices(DeviceObject, ext);
        NuddcKsUnregisterPowerMgmt(DeviceObject, ext);
        if (ext->Adapter != NULL) {
            ext->Adapter->OnSurpriseRemoval();
        }
        NTSTATUS status = PcDispatchIrp(DeviceObject, Irp);
        if (ext->Adapter != NULL) {
            CAdapterCommon* toRelease = ext->Adapter;
            ext->Adapter = NULL;
            toRelease->Release();
        }
        return status;
    }

    case IRP_MN_REMOVE_DEVICE: {
        /*
         * Unregister power management once (SDV 1:1 pairing), release our held
         * Wave/Topology references BEFORE PcDispatchIrp so PortCls destroys port
         * objects cleanly prior to IoDeleteDevice(DeviceObject), and save/clear
         * ext->Adapter BEFORE PcDispatchIrp. Release our Adapter reference AFTER
         * PcDispatchIrp tears down subdevices; CAdapterCommon::~CAdapterCommon()
         * performs InterfaceDereference once the final reference drops.
         */
        CAdapterCommon* adapter     = ext->Adapter;
        PUNKNOWN        unknownWave = ext->UnknownWave;
        PUNKNOWN        unknownTopo = ext->UnknownTopology;

        ext->Adapter                = NULL;
        ext->UnknownWave            = NULL;
        ext->UnknownTopology        = NULL;
        ext->PhysicalConnRegistered = FALSE;
        ext->WaveSubdevRegistered   = FALSE;
        ext->TopoSubdevRegistered   = FALSE;

        NuddcKsUnregisterPowerMgmt(DeviceObject, ext);

        NuddcReleaseUnknown(&unknownTopo);
        NuddcReleaseUnknown(&unknownWave);
        if (adapter != NULL) {
            adapter->OnSurpriseRemoval();
        }

        NTSTATUS status = PcDispatchIrp(DeviceObject, Irp);
        if (adapter != NULL) {
            adapter->Release();
        }
        return status;
    }

    default:
        return PcDispatchIrp(DeviceObject, Irp);
    }
}

#pragma code_seg("INIT")

extern "C" DRIVER_INITIALIZE DriverEntry;

_Use_decl_annotations_
extern "C" NTSTATUS
DriverEntry(
    PDRIVER_OBJECT  DriverObject,
    PUNICODE_STRING RegistryPath
)
{
    PAGED_CODE();

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    NTSTATUS status = PcInitializeAdapterDriver(
        DriverObject,
        RegistryPath,
        NuddcKsAddDevice
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_KS_LOG_ERR("PcInitializeAdapterDriver failed: 0x%08X", status);
        return status;
    }

    /* Hook IRP_MJ_PNP to handle QueryStop / SurpriseRemoval / Stop / Remove */
    DriverObject->MajorFunction[IRP_MJ_PNP] = NuddcKsPnpDispatch;

    return STATUS_SUCCESS;
}

#pragma code_seg()
