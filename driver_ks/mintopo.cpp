/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * mintopo.cpp - Minimal 2-pin direct-wired Topology miniport implementation.
 *
 * Pin 0 (KSPIN_TOPO_WAVEOUT_SOURCE, KSCATEGORY_AUDIO) connects straight to
 * Pin 1 (KSNODETYPE_SPEAKER) with ZERO HW Volume/Mute nodes, plus full
 * KSPROPERTY_JACK_DESCRIPTION (IsConnected=TRUE, ChannelMapping=0x3) and
 * KSPROPERTY_JACK_DESCRIPTION2 support.
 */
#include "mintopo.h"

namespace {

static KSDATARANGE g_TopoBridgeDataRange = {
    sizeof(KSDATARANGE),
    0UL,
    0UL,
    0UL,
    { STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO) },
    { STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG) },
    { STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE) }
};

static PKSDATARANGE g_TopoBridgeDataRangePtrs[] = {
    &g_TopoBridgeDataRange
};

static PCPIN_DESCRIPTOR g_TopoPins[] = {
    /* Pin 0: KSPIN_TOPO_WAVEOUT_SOURCE (input from WaveRT bridge pin 1) */
    {
        0UL,
        0UL,
        0UL,
        NULL,
        {
            0UL,
            NULL,
            0UL,
            NULL,
            ARRAYSIZE(g_TopoBridgeDataRangePtrs),
            g_TopoBridgeDataRangePtrs,
            KSPIN_DATAFLOW_IN,
            KSPIN_COMMUNICATION_NONE,
            &KSCATEGORY_AUDIO,
            NULL,
            { 0LL }
        }
    },
    /* Pin 1: Speaker/DDC digital endpoint destination */
    {
        0UL,
        0UL,
        0UL,
        NULL,
        {
            0UL,
            NULL,
            0UL,
            NULL,
            ARRAYSIZE(g_TopoBridgeDataRangePtrs),
            g_TopoBridgeDataRangePtrs,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_NONE,
            &KSNODETYPE_SPEAKER,
            NULL,
            { 0LL }
        }
    }
};

/* Direct wire Pin 0 -> Pin 1 (zero HW Volume/Mute nodes) */
static PCCONNECTION_DESCRIPTOR g_TopoConnections[] = {
    { PCFILTER_NODE, NUDDC_TOPO_PIN_WAVEOUT_IN, PCFILTER_NODE, NUDDC_TOPO_PIN_SPEAKER_OUT }
};

static GUID g_TopoCategories[] = {
    { STATICGUIDOF(KSCATEGORY_AUDIO) },
    { STATICGUIDOF(KSCATEGORY_TOPOLOGY) }
};

static PCPROPERTY_ITEM g_TopoFilterProperties[] = {
    {
        &KSPROPSETID_Jack,
        KSPROPERTY_JACK_DESCRIPTION,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        CMiniportTopology::PropertyHandlerTopoFilter
    },
    {
        &KSPROPSETID_Jack,
        KSPROPERTY_JACK_DESCRIPTION2,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        CMiniportTopology::PropertyHandlerTopoFilter
    }
};

static PCAUTOMATION_TABLE g_TopoFilterAutomation = {
    sizeof(PCPROPERTY_ITEM),
    ARRAYSIZE(g_TopoFilterProperties),
    g_TopoFilterProperties,
    0UL,
    0UL,
    NULL,
    0UL,
    0UL,
    NULL,
    0UL
};

static PCFILTER_DESCRIPTOR g_TopoFilterDescriptor = {
    0UL,
    &g_TopoFilterAutomation,
    sizeof(PCPIN_DESCRIPTOR),
    ARRAYSIZE(g_TopoPins),
    g_TopoPins,
    sizeof(PCNODE_DESCRIPTOR),
    0UL,
    NULL,
    ARRAYSIZE(g_TopoConnections),
    g_TopoConnections,
    ARRAYSIZE(g_TopoCategories),
    g_TopoCategories
};

} // anonymous namespace

#pragma code_seg("PAGE")

_Use_decl_annotations_
NTSTATUS
CreateMiniportTopology(
    PUNKNOWN* OutUnknown,
    PUNKNOWN  OuterUnknown
)
{
    PAGED_CODE();

    if (OutUnknown == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutUnknown = NULL;

    CMiniportTopology* obj =
        new (POOL_FLAG_NON_PAGED, NUDDC_KS_TAG_OBJ) CMiniportTopology(OuterUnknown);
    if (obj == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    obj->AddRef();
    NTSTATUS status = obj->QueryInterface(
        IID_IMiniportTopology,
        reinterpret_cast<PVOID*>(OutUnknown)
    );
    obj->Release();
    return status;
}

CMiniportTopology::CMiniportTopology(
    _In_opt_ PUNKNOWN OuterUnknown
)
    : CUnknown(OuterUnknown)
    , m_Adapter(NULL)
    , m_Port(NULL)
{
    PAGED_CODE();
}

CMiniportTopology::~CMiniportTopology()
{
    PAGED_CODE();

    if (m_Port != NULL) {
        m_Port->Release();
        m_Port = NULL;
    }
    if (m_Adapter != NULL) {
        m_Adapter->Release();
        m_Adapter = NULL;
    }
}

STDMETHODIMP
CMiniportTopology::NonDelegatingQueryInterface(
    _In_         REFIID Interface,
    _COM_Outptr_ PVOID* Object
)
{
    PAGED_CODE();

    if (Object == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    if (IsEqualGUIDAligned(Interface, IID_IUnknown)) {
        *Object = static_cast<PVOID>(static_cast<PUNKNOWN>(static_cast<PMINIPORTTOPOLOGY>(this)));
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniport)) {
        *Object = static_cast<PVOID>(static_cast<PMINIPORT>(this));
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniportTopology)) {
        *Object = static_cast<PVOID>(static_cast<PMINIPORTTOPOLOGY>(this));
    } else {
        *Object = NULL;
        return STATUS_NOINTERFACE;
    }

    static_cast<PUNKNOWN>(*Object)->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportTopology::Init(
    _In_ PUNKNOWN      UnknownAdapter,
    _In_ PRESOURCELIST ResourceList,
    _In_ PPORTTOPOLOGY Port
)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(ResourceList);

    if (UnknownAdapter == NULL || Port == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    if (m_Port != NULL) {
        m_Port->Release();
        m_Port = NULL;
    }
    if (m_Adapter != NULL) {
        m_Adapter->Release();
        m_Adapter = NULL;
    }

    NTSTATUS status = UnknownAdapter->QueryInterface(
        IID_INuddcKsAdapter,
        reinterpret_cast<PVOID*>(&m_Adapter)
    );
    if (!NT_SUCCESS(status) || m_Adapter == NULL) {
        return NT_SUCCESS(status) ? STATUS_NOINTERFACE : status;
    }

    m_Port = Port;
    m_Port->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportTopology::GetDescription(
    _Out_ PPCFILTER_DESCRIPTOR* Description
)
{
    PAGED_CODE();

    if (Description == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    *Description = &g_TopoFilterDescriptor;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportTopology::DataRangeIntersection(
    _In_ ULONG        PinId,
    _In_ PKSDATARANGE DataRange,
    _In_ PKSDATARANGE MatchingDataRange,
    _In_ ULONG        OutputBufferLength,
    _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
    _Out_ PULONG      ResultantFormatLength
)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(PinId);
    UNREFERENCED_PARAMETER(DataRange);
    UNREFERENCED_PARAMETER(MatchingDataRange);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(ResultantFormat);

    if (ResultantFormatLength != NULL) {
        *ResultantFormatLength = 0UL;
    }
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
NTSTATUS
CMiniportTopology::PropertyHandlerTopoFilter(
    PPCPROPERTY_REQUEST PropertyRequest
)
{
    PAGED_CODE();

    if (PropertyRequest == NULL ||
        PropertyRequest->PropertyItem == NULL ||
        PropertyRequest->PropertyItem->Set == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!IsEqualGUIDAligned(*PropertyRequest->PropertyItem->Set, KSPROPSETID_Jack)) {
        return STATUS_NOT_SUPPORTED;
    }

    /* Accept both 4-byte ULONG PinId (SYSVAD / AudioEndpointBuilder) and 8-byte KSP_PIN tail */
    if ((PropertyRequest->Verb & KSPROPERTY_TYPE_BASICSUPPORT) != 0UL) {
        if (PropertyRequest->Instance != NULL && PropertyRequest->InstanceSize >= sizeof(ULONG)) {
            const ULONG pinId = *reinterpret_cast<const ULONG*>(PropertyRequest->Instance);
            if (pinId != NUDDC_TOPO_PIN_SPEAKER_OUT) {
                return STATUS_INVALID_PARAMETER;
            }
        }
        return NuddcPropertyHandlerBasicSupport(
            PropertyRequest,
            KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT,
            0xFFFFUL /* VT_ILLEGAL */
        );
    }

    if ((PropertyRequest->Verb & KSPROPERTY_TYPE_GET) == 0UL) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    if (PropertyRequest->Instance == NULL || PropertyRequest->InstanceSize < sizeof(ULONG)) {
        return STATUS_INVALID_PARAMETER;
    }

    const ULONG pinId = *reinterpret_cast<const ULONG*>(PropertyRequest->Instance);
    if (pinId != NUDDC_TOPO_PIN_SPEAKER_OUT) {
        return STATUS_INVALID_PARAMETER;
    }

    if (PropertyRequest->PropertyItem->Id == KSPROPERTY_JACK_DESCRIPTION) {
        const ULONG cbNeeded = sizeof(KSMULTIPLE_ITEM) + sizeof(KSJACK_DESCRIPTION);
        if (PropertyRequest->ValueSize == 0UL) {
            PropertyRequest->ValueSize = cbNeeded;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (PropertyRequest->ValueSize < cbNeeded) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        if (PropertyRequest->Value == NULL) {
            return STATUS_INVALID_PARAMETER;
        }

        PKSMULTIPLE_ITEM item = reinterpret_cast<PKSMULTIPLE_ITEM>(PropertyRequest->Value);
        item->Size  = cbNeeded;
        item->Count = 1UL;

        PKSJACK_DESCRIPTION jack = reinterpret_cast<PKSJACK_DESCRIPTION>(item + 1);
        RtlZeroMemory(jack, sizeof(*jack));
        jack->ChannelMapping = KSAUDIO_SPEAKER_STEREO; /* 0x3 */
        jack->Color          = 0x00000000UL;
        jack->ConnectionType = eConnTypeOtherDigital;
        jack->GeoLocation    = eGeoLocRear;
        jack->GenLocation    = eGenLocPrimaryBox;
        jack->PortConnection = ePortConnIntegratedDevice;
        jack->IsConnected    = TRUE;

        PropertyRequest->ValueSize = cbNeeded;
        return STATUS_SUCCESS;
    }

    if (PropertyRequest->PropertyItem->Id == KSPROPERTY_JACK_DESCRIPTION2) {
        const ULONG cbNeeded = sizeof(KSMULTIPLE_ITEM) + sizeof(KSJACK_DESCRIPTION2);
        if (PropertyRequest->ValueSize == 0UL) {
            PropertyRequest->ValueSize = cbNeeded;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (PropertyRequest->ValueSize < cbNeeded) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        if (PropertyRequest->Value == NULL) {
            return STATUS_INVALID_PARAMETER;
        }

        PKSMULTIPLE_ITEM item = reinterpret_cast<PKSMULTIPLE_ITEM>(PropertyRequest->Value);
        item->Size  = cbNeeded;
        item->Count = 1UL;

        PKSJACK_DESCRIPTION2 jack2 = reinterpret_cast<PKSJACK_DESCRIPTION2>(item + 1);
        RtlZeroMemory(jack2, sizeof(*jack2));
        jack2->DeviceStateInfo  = 0UL;
        jack2->JackCapabilities = 0UL;

        PropertyRequest->ValueSize = cbNeeded;
        return STATUS_SUCCESS;
    }

    return STATUS_NOT_SUPPORTED;
}

#pragma code_seg()
