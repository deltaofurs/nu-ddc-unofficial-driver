/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * minwavert.cpp - PortCls WaveRT miniport filter implementation for nuddc_ks.sys.
 *
 * Exposes discrete single-rate 32-bit 2ch PCM KSDATARANGE_AUDIO entries with
 * KSDATARANGE_ATTRIBUTES + KSATTRIBUTEID_AUDIOSIGNALPROCESSING_MODE matching
 * parent Caps.SupportedRatesMask (44.1-384 kHz, never a continuous range),
 * validates WAVE_FORMAT_EXTENSIBLE (wValidBitsPerSample in {32,24,16}) and
 * legacy 32-bit WAVE_FORMAT_PCM, and implements IMiniportAudioSignalProcessing
 * (DEFAULT + RAW), DataRangeIntersection, KSPROPERTY_PIN_PROPOSEDATAFORMAT,
 * and KSPROPERTY_PIN_PROPOSEDATAFORMAT2.
 */
#include "minwavert.h"
#include "minwavertstream.h"

namespace {

/* Unpadded KSDATAFORMAT + WAVEFORMATEX size (82B on x64 vs padded 88B struct) */
static constexpr ULONG kMinWaveFormatExSize =
    static_cast<ULONG>(sizeof(KSDATAFORMAT) + sizeof(WAVEFORMATEX));
C_ASSERT(FIELD_OFFSET(KSDATAFORMAT_WAVEFORMATEX, WaveFormatEx) == sizeof(KSDATAFORMAT));
C_ASSERT(kMinWaveFormatExSize == 82UL);

struct NUDDC_RATE_TABLE_ENTRY {
    ULONG RateBit;
    ULONG RateHz;
};

static const NUDDC_RATE_TABLE_ENTRY g_V1DiscreteRates[NUDDC_MAX_DISCRETE_RATES] = {
    { NUDDC_RATE_BIT_44100,   44100UL },
    { NUDDC_RATE_BIT_48000,   48000UL },
    { NUDDC_RATE_BIT_88200,   88200UL },
    { NUDDC_RATE_BIT_96000,   96000UL },
    { NUDDC_RATE_BIT_176400, 176400UL },
    { NUDDC_RATE_BIT_192000, 192000UL },
    { NUDDC_RATE_BIT_352800, 352800UL },
    { NUDDC_RATE_BIT_384000, 384000UL }
};

/* Attribute list paired with each KSDATARANGE_AUDIO (KSDATARANGE_ATTRIBUTES) */
static KSATTRIBUTE g_PinDataRangeSignalProcessingModeAttribute = {
    sizeof(KSATTRIBUTE),
    0UL,
    { STATICGUIDOF(KSATTRIBUTEID_AUDIOSIGNALPROCESSING_MODE) }
};

static PKSATTRIBUTE g_PinDataRangeAttributes[] = {
    &g_PinDataRangeSignalProcessingModeAttribute
};

static KSATTRIBUTE_LIST g_PinDataRangeAttributeList = {
    ARRAYSIZE(g_PinDataRangeAttributes),
    g_PinDataRangeAttributes
};

/* Bridge pin data range (Wave Pin 1 -> Topology Pin 0) */
static KSDATARANGE g_WaveBridgeDataRange = {
    sizeof(KSDATARANGE),
    0UL,
    0UL,
    0UL,
    { STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO) },
    { STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG) },
    { STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE) }
};

static PKSDATARANGE g_WaveBridgeDataRangePtrs[] = {
    &g_WaveBridgeDataRange
};

/* Single DAC node inside WaveRT filter */
static PCNODE_DESCRIPTOR g_WaveNodes[] = {
    {
        0UL,
        NULL,
        &KSNODETYPE_DAC,
        &KSNODETYPE_DAC
    }
};

/* Internal connections: Host Sink (Pin 0) -> DAC (Node 0 Pin 1), DAC (Node 0 Pin 0) -> Bridge Out (Pin 1) */
static PCCONNECTION_DESCRIPTOR g_WaveConnections[] = {
    { PCFILTER_NODE,      NUDDC_WAVE_PIN_HOST_SINK,  NUDDC_WAVE_NODE_DAC, 1UL },
    { NUDDC_WAVE_NODE_DAC, 0UL,                      PCFILTER_NODE,       NUDDC_WAVE_PIN_BRIDGE_OUT }
};

static GUID g_WaveCategories[] = {
    { STATICGUIDOF(KSCATEGORY_AUDIO) },
    { STATICGUIDOF(KSCATEGORY_RENDER) },
    { STATICGUIDOF(KSCATEGORY_REALTIME) }
};

static PCPROPERTY_ITEM g_WaveFilterProperties[] = {
    {
        &KSPROPSETID_Pin,
        KSPROPERTY_PIN_PROPOSEDATAFORMAT,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_SET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        CMiniportWaveRT::PropertyHandlerWaveFilter
    },
    {
        &KSPROPSETID_Pin,
        KSPROPERTY_PIN_PROPOSEDATAFORMAT2,
        PCPROPERTY_ITEM_FLAG_GET | PCPROPERTY_ITEM_FLAG_BASICSUPPORT,
        CMiniportWaveRT::PropertyHandlerWaveFilter
    }
};

static PCAUTOMATION_TABLE g_WaveFilterAutomation = {
    sizeof(PCPROPERTY_ITEM),
    ARRAYSIZE(g_WaveFilterProperties),
    g_WaveFilterProperties,
    0UL,
    0UL,
    NULL,
    0UL,
    0UL,
    NULL,
    0UL
};

static const GUID g_WildcardGuid = {
    0x00000000UL,
    0x0000U,
    0x0000U,
    { 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U }
};

#pragma code_seg("PAGE")

static BOOLEAN
IsWildcardOrEqualGuid(
    _In_ REFGUID Candidate,
    _In_ REFGUID Expected
)
{
    PAGED_CODE();
    return (IsEqualGUIDAligned(Candidate, g_WildcardGuid) ||
            IsEqualGUIDAligned(Candidate, Expected)) ? TRUE : FALSE;
}

} // anonymous namespace

_Use_decl_annotations_
NTSTATUS
CreateMiniportWaveRT(
    PUNKNOWN* OutUnknown,
    PUNKNOWN  OuterUnknown
)
{
    PAGED_CODE();

    if (OutUnknown == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutUnknown = NULL;

    CMiniportWaveRT* obj =
        new (POOL_FLAG_NON_PAGED, NUDDC_KS_TAG_OBJ) CMiniportWaveRT(OuterUnknown);
    if (obj == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PUNKNOWN unk = static_cast<PUNKNOWN>(static_cast<PMINIPORTWAVERT>(obj));
    unk->AddRef();
    *OutUnknown = unk;
    return STATUS_SUCCESS;
}

CMiniportWaveRT::CMiniportWaveRT(
    _In_opt_ PUNKNOWN OuterUnknown
)
    : CUnknown(OuterUnknown)
    , m_Adapter(NULL)
    , m_Port(NULL)
    , m_SupportedRatesMask(0UL)
{
    PAGED_CODE();
    NuddcKsZeroMemScalar(m_HostDataRanges, sizeof(m_HostDataRanges));
    NuddcKsZeroMemScalar(m_HostDataRangePtrs, sizeof(m_HostDataRangePtrs));
    NuddcKsZeroMemScalar(m_PinDescriptors, sizeof(m_PinDescriptors));
    NuddcKsZeroMemScalar(&m_FilterDescriptor, sizeof(m_FilterDescriptor));
}

CMiniportWaveRT::~CMiniportWaveRT()
{
    PAGED_CODE();

    NuddcReleaseUnknown(reinterpret_cast<PUNKNOWN*>(&m_Port));
    NuddcReleaseUnknown(reinterpret_cast<PUNKNOWN*>(&m_Adapter));
}

STDMETHODIMP
CMiniportWaveRT::NonDelegatingQueryInterface(
    _In_         REFIID Interface,
    _COM_Outptr_ PVOID* Object
)
{
    PAGED_CODE();

    const NUDDC_QI_ENTRY entries[4] = {
        { &IID_IUnknown,                       static_cast<PUNKNOWN>(static_cast<PMINIPORTWAVERT>(this)) },
        { &IID_IMiniport,                      static_cast<PMINIPORT>(this) },
        { &IID_IMiniportWaveRT,                static_cast<PMINIPORTWAVERT>(this) },
        { &IID_IMiniportAudioSignalProcessing, static_cast<IMiniportAudioSignalProcessing*>(this) }
    };
    return NuddcQueryInterfaceTable(entries, ARRAYSIZE(entries), Interface, Object);
}

ULONG
CMiniportWaveRT::RateHzToBit(
    _In_ ULONG RateHz
)
{
    PAGED_CODE();
    for (ULONG i = 0UL; i < ARRAYSIZE(g_V1DiscreteRates); ++i) {
        if (g_V1DiscreteRates[i].RateHz == RateHz) {
            return g_V1DiscreteRates[i].RateBit;
        }
    }
    return 0UL;
}

VOID
CMiniportWaveRT::FillWaveFormatExtensible(
    _Out_ PKSDATAFORMAT_WAVEFORMATEXTENSIBLE OutFormat,
    _In_  ULONG                              SampleRateHz,
    _In_  ULONG                              ContainerBitsPerSample,
    _In_  ULONG                              ValidBitsPerSample
)
{
    PAGED_CODE();
    NuddcKsZeroMemScalar(OutFormat, sizeof(*OutFormat));

    const ULONG containerBits =
        (ContainerBitsPerSample == 16UL || ContainerBitsPerSample == 24UL)
        ? ContainerBitsPerSample
        : 32UL;
    const ULONG validBits = (ValidBitsPerSample > 0UL && ValidBitsPerSample <= containerBits)
        ? ValidBitsPerSample
        : containerBits;
    const ULONG blockAlign = (containerBits / 8UL) * NUDDC_CHANNELS;

    OutFormat->DataFormat.FormatSize  = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    OutFormat->DataFormat.SampleSize  = blockAlign;
    OutFormat->DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    OutFormat->DataFormat.SubFormat   = KSDATAFORMAT_SUBTYPE_PCM;
    OutFormat->DataFormat.Specifier   = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;

    OutFormat->WaveFormatExt.Format.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
    OutFormat->WaveFormatExt.Format.nChannels       = NUDDC_CHANNELS;
    OutFormat->WaveFormatExt.Format.nSamplesPerSec  = SampleRateHz;
    OutFormat->WaveFormatExt.Format.nAvgBytesPerSec = SampleRateHz * blockAlign;
    OutFormat->WaveFormatExt.Format.nBlockAlign     = static_cast<WORD>(blockAlign);
    OutFormat->WaveFormatExt.Format.wBitsPerSample  = static_cast<WORD>(containerBits);
    OutFormat->WaveFormatExt.Format.cbSize          =
        static_cast<WORD>(sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX));

    OutFormat->WaveFormatExt.Samples.wValidBitsPerSample = static_cast<WORD>(validBits);
    OutFormat->WaveFormatExt.dwChannelMask               = KSAUDIO_SPEAKER_STEREO;
    OutFormat->WaveFormatExt.SubFormat                   = KSDATAFORMAT_SUBTYPE_PCM;
}

_Use_decl_annotations_
VOID
CMiniportWaveRT::BuildDynamicDescriptors()
{
    PAGED_CODE();

    ULONG hostDataRangeCount    = 0UL;
    ULONG hostDataRangePtrCount = 0UL;
    for (ULONG i = 0UL; i < ARRAYSIZE(g_V1DiscreteRates); ++i) {
        if ((m_SupportedRatesMask & g_V1DiscreteRates[i].RateBit) == 0UL) {
            continue;
        }

        KSDATARANGE_AUDIO* dr = &m_HostDataRanges[hostDataRangeCount];
        NuddcKsZeroMemScalar(dr, sizeof(*dr));
        dr->DataRange.FormatSize   = sizeof(KSDATARANGE_AUDIO);
        dr->DataRange.Flags        = KSDATARANGE_ATTRIBUTES;
        dr->DataRange.MajorFormat  = KSDATAFORMAT_TYPE_AUDIO;
        dr->DataRange.SubFormat    = KSDATAFORMAT_SUBTYPE_PCM;
        dr->DataRange.Specifier    = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
        dr->MaximumChannels        = NUDDC_CHANNELS;
        dr->MinimumBitsPerSample   = 16UL;
        dr->MaximumBitsPerSample   = 32UL;
        dr->MinimumSampleFrequency = g_V1DiscreteRates[i].RateHz;
        dr->MaximumSampleFrequency = g_V1DiscreteRates[i].RateHz;

        m_HostDataRangePtrs[hostDataRangePtrCount++] = reinterpret_cast<PKSDATARANGE>(dr);
        m_HostDataRangePtrs[hostDataRangePtrCount++] =
            reinterpret_cast<PKSDATARANGE>(&g_PinDataRangeAttributeList);
        ++hostDataRangeCount;
    }

    NuddcKsZeroMemScalar(m_PinDescriptors, sizeof(m_PinDescriptors));

    /* Pin 0: Host render sink pin (MaxGlobal=1, single active WASAPI WaveRT pin) */
    m_PinDescriptors[NUDDC_WAVE_PIN_HOST_SINK].MaxGlobalInstanceCount          = 1UL;
    m_PinDescriptors[NUDDC_WAVE_PIN_HOST_SINK].MaxFilterInstanceCount          = 1UL;
    m_PinDescriptors[NUDDC_WAVE_PIN_HOST_SINK].KsPinDescriptor.DataRangesCount = hostDataRangePtrCount;
    m_PinDescriptors[NUDDC_WAVE_PIN_HOST_SINK].KsPinDescriptor.DataRanges      = m_HostDataRangePtrs;
    m_PinDescriptors[NUDDC_WAVE_PIN_HOST_SINK].KsPinDescriptor.DataFlow        = KSPIN_DATAFLOW_IN;
    m_PinDescriptors[NUDDC_WAVE_PIN_HOST_SINK].KsPinDescriptor.Communication   = KSPIN_COMMUNICATION_SINK;
    m_PinDescriptors[NUDDC_WAVE_PIN_HOST_SINK].KsPinDescriptor.Category        = &KSCATEGORY_AUDIO;

    /* Pin 1: Hardwired bridge output pin to Topology filter Pin 0 */
    m_PinDescriptors[NUDDC_WAVE_PIN_BRIDGE_OUT].KsPinDescriptor.DataRangesCount = ARRAYSIZE(g_WaveBridgeDataRangePtrs);
    m_PinDescriptors[NUDDC_WAVE_PIN_BRIDGE_OUT].KsPinDescriptor.DataRanges      = g_WaveBridgeDataRangePtrs;
    m_PinDescriptors[NUDDC_WAVE_PIN_BRIDGE_OUT].KsPinDescriptor.DataFlow        = KSPIN_DATAFLOW_OUT;
    m_PinDescriptors[NUDDC_WAVE_PIN_BRIDGE_OUT].KsPinDescriptor.Communication   = KSPIN_COMMUNICATION_NONE;
    m_PinDescriptors[NUDDC_WAVE_PIN_BRIDGE_OUT].KsPinDescriptor.Category        = &KSCATEGORY_AUDIO;

    NuddcKsZeroMemScalar(&m_FilterDescriptor, sizeof(m_FilterDescriptor));
    m_FilterDescriptor.AutomationTable = &g_WaveFilterAutomation;
    m_FilterDescriptor.PinSize         = sizeof(PCPIN_DESCRIPTOR);
    m_FilterDescriptor.PinCount        = ARRAYSIZE(m_PinDescriptors);
    m_FilterDescriptor.Pins            = m_PinDescriptors;
    m_FilterDescriptor.NodeSize        = sizeof(PCNODE_DESCRIPTOR);
    m_FilterDescriptor.NodeCount       = ARRAYSIZE(g_WaveNodes);
    m_FilterDescriptor.Nodes           = g_WaveNodes;
    m_FilterDescriptor.ConnectionCount = ARRAYSIZE(g_WaveConnections);
    m_FilterDescriptor.Connections     = g_WaveConnections;
    m_FilterDescriptor.CategoryCount   = ARRAYSIZE(g_WaveCategories);
    m_FilterDescriptor.Categories      = g_WaveCategories;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRT::Init(
    _In_ PUNKNOWN      UnknownAdapter,
    _In_ PRESOURCELIST ResourceList,
    _In_ PPORTWAVERT   Port
)
{
    PAGED_CODE();
    UNREFERENCED_PARAMETER(ResourceList);

    if (UnknownAdapter == NULL || Port == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    NuddcReleaseUnknown(reinterpret_cast<PUNKNOWN*>(&m_Port));
    NuddcReleaseUnknown(reinterpret_cast<PUNKNOWN*>(&m_Adapter));

    NTSTATUS status = UnknownAdapter->QueryInterface(
        IID_INuddcKsAdapter,
        reinterpret_cast<PVOID*>(&m_Adapter)
    );
    if (!NT_SUCCESS(status) || m_Adapter == NULL) {
        return NT_SUCCESS(status) ? STATUS_NOINTERFACE : status;
    }

    m_Port = Port;
    m_Port->AddRef();

    const NUDDC_KS_CAPS* caps = m_Adapter->GetCaps();
    m_SupportedRatesMask = (caps != NULL)
        ? (caps->SupportedRatesMask & NUDDC_RATE_MASK_V1_ALL)
        : 0UL;

    if (m_SupportedRatesMask == 0UL) {
        /* Defensive fallback if parent reported no v1 rates */
        m_SupportedRatesMask = NUDDC_RATE_BIT_44100 | NUDDC_RATE_BIT_48000;
    }

    BuildDynamicDescriptors();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRT::GetDescription(
    _Out_ PPCFILTER_DESCRIPTOR* Description
)
{
    PAGED_CODE();

    if (Description == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    *Description = &m_FilterDescriptor;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRT::GetDeviceDescription(
    _Out_ PDEVICE_DESCRIPTION DeviceDescription
)
{
    PAGED_CODE();

    if (DeviceDescription == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    /* SYSVAD-aligned virtual WaveRT DMA description so HAL IoGetDmaAdapter succeeds
     * cleanly on x64 Windows when static child PDO exposes no PCI bus interface. */
    NuddcKsZeroMemScalar(DeviceDescription, sizeof(*DeviceDescription));
    DeviceDescription->Version           = DEVICE_DESCRIPTION_VERSION;
    DeviceDescription->Master            = TRUE;
    DeviceDescription->ScatterGather     = TRUE;
    DeviceDescription->Dma32BitAddresses = TRUE;
    DeviceDescription->Dma64BitAddresses = FALSE;
    DeviceDescription->InterfaceType     = PCIBus;
    DeviceDescription->MaximumLength     = 0xFFFFFFFFUL;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRT::GetModes(
    _In_                                        ULONG  Pin,
    _Out_writes_opt_(*NumSignalProcessingModes) GUID*  SignalProcessingModes,
    _Inout_                                     ULONG* NumSignalProcessingModes
)
{
    PAGED_CODE();

    if (NumSignalProcessingModes == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Pin == NUDDC_WAVE_PIN_BRIDGE_OUT) {
        *NumSignalProcessingModes = 0UL;
        return STATUS_NOT_SUPPORTED;
    }

    if (Pin != NUDDC_WAVE_PIN_HOST_SINK) {
        *NumSignalProcessingModes = 0UL;
        return STATUS_INVALID_PARAMETER;
    }

    const ULONG modeCount = 2UL;
    if (SignalProcessingModes == NULL) {
        *NumSignalProcessingModes = modeCount;
        return STATUS_SUCCESS;
    }

    if (*NumSignalProcessingModes < modeCount) {
        *NumSignalProcessingModes = modeCount;
        return STATUS_BUFFER_TOO_SMALL;
    }

    SignalProcessingModes[0] = AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
    SignalProcessingModes[1] = AUDIO_SIGNALPROCESSINGMODE_RAW;
    *NumSignalProcessingModes = modeCount;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
CMiniportWaveRT::ValidateDataFormat(
    PKSDATAFORMAT DataFormat,
    PULONG        OutSampleRateHz,
    PULONG        OutContainerBitsPerSample,
    PULONG        OutValidBitsPerSample
) const
{
    PAGED_CODE();

    if (DataFormat == NULL ||
        OutSampleRateHz == NULL ||
        OutContainerBitsPerSample == NULL ||
        OutValidBitsPerSample == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    *OutSampleRateHz           = 0UL;
    *OutContainerBitsPerSample = 0UL;
    *OutValidBitsPerSample     = 0UL;

    if (DataFormat->FormatSize < kMinWaveFormatExSize) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!IsEqualGUIDAligned(DataFormat->MajorFormat, KSDATAFORMAT_TYPE_AUDIO) ||
        !IsEqualGUIDAligned(DataFormat->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) ||
        !IsEqualGUIDAligned(DataFormat->Specifier, KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)) {
        return STATUS_NO_MATCH;
    }

    const WAVEFORMATEX* wfx =
        &reinterpret_cast<const KSDATAFORMAT_WAVEFORMATEX*>(DataFormat)->WaveFormatEx;

    const ULONG containerBits = static_cast<ULONG>(wfx->wBitsPerSample);
    if (wfx->nChannels != NUDDC_CHANNELS ||
        containerBits < 16UL || containerBits > 32UL || (containerBits & 7UL) != 0UL) {
        return STATUS_NO_MATCH;
    }

    const ULONG expectedStride = (containerBits / 8UL) * NUDDC_CHANNELS;
    if (wfx->nBlockAlign != static_cast<WORD>(expectedStride)) {
        return STATUS_NO_MATCH;
    }

    const ULONG rateHz  = wfx->nSamplesPerSec;
    const ULONG rateBit = RateHzToBit(rateHz);
    if (rateBit == 0UL || (m_SupportedRatesMask & rateBit) == 0UL) {
        return STATUS_NO_MATCH;
    }

    if (wfx->nAvgBytesPerSec != rateHz * expectedStride) {
        return STATUS_NO_MATCH;
    }

    ULONG validBits = containerBits;
    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        if (DataFormat->FormatSize < sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE) ||
            wfx->cbSize < static_cast<WORD>(sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
            return STATUS_NO_MATCH;
        }

        const WAVEFORMATEXTENSIBLE* wfext =
            reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);

        if (!IsEqualGUIDAligned(wfext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) {
            return STATUS_NO_MATCH;
        }

        if (wfext->dwChannelMask != KSAUDIO_SPEAKER_STEREO &&
            wfext->dwChannelMask != 0UL) {
            return STATUS_NO_MATCH;
        }

        validBits = static_cast<ULONG>(wfext->Samples.wValidBitsPerSample);
        if (validBits == 0UL) {
            validBits = containerBits;
        }
        if (validBits < 16UL || validBits > containerBits || (validBits & 7UL) != 0UL) {
            return STATUS_NO_MATCH;
        }
    } else if (wfx->wFormatTag != WAVE_FORMAT_PCM || wfx->cbSize != 0U) {
        return STATUS_NO_MATCH;
    }

    *OutSampleRateHz           = rateHz;
    *OutContainerBitsPerSample = containerBits;
    *OutValidBitsPerSample     = validBits;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRT::DataRangeIntersection(
    _In_ ULONG        PinId,
    _In_ PKSDATARANGE DataRange,
    _In_ PKSDATARANGE MatchingDataRange,
    _In_ ULONG        OutputBufferLength,
    _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
    _Out_ PULONG      ResultantFormatLength
)
{
    PAGED_CODE();

    if (ResultantFormatLength == NULL || DataRange == NULL || MatchingDataRange == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *ResultantFormatLength = 0UL;

    if (PinId != NUDDC_WAVE_PIN_HOST_SINK) {
        return STATUS_NOT_SUPPORTED;
    }

    if (DataRange->FormatSize < sizeof(KSDATARANGE) ||
        MatchingDataRange->FormatSize < sizeof(KSDATARANGE_AUDIO)) {
        return STATUS_NO_MATCH;
    }

    if (!IsWildcardOrEqualGuid(DataRange->MajorFormat, KSDATAFORMAT_TYPE_AUDIO) ||
        !IsWildcardOrEqualGuid(DataRange->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) {
        return STATUS_NO_MATCH;
    }

    if (!IsWildcardOrEqualGuid(DataRange->Specifier, KSDATAFORMAT_SPECIFIER_WAVEFORMATEX) &&
        !IsEqualGUIDAligned(DataRange->Specifier, KSDATAFORMAT_SPECIFIER_NONE)) {
        return STATUS_NO_MATCH;
    }

    const KSDATARANGE_AUDIO* myAudio = reinterpret_cast<const KSDATARANGE_AUDIO*>(MatchingDataRange);

    /* MyDataRange is always one of our discrete single-rate 2ch 32-bit entries */
    if (myAudio->MinimumSampleFrequency != myAudio->MaximumSampleFrequency) {
        return STATUS_NO_MATCH;
    }

    const ULONG rateHz  = myAudio->MaximumSampleFrequency;
    const ULONG rateBit = RateHzToBit(rateHz);
    if (rateBit == 0UL || (m_SupportedRatesMask & rateBit) == 0UL) {
        return STATUS_NO_MATCH;
    }

    ULONG chosenBits = 32UL;
    if (DataRange->FormatSize >= sizeof(KSDATARANGE_AUDIO)) {
        const KSDATARANGE_AUDIO* clientAudio = reinterpret_cast<const KSDATARANGE_AUDIO*>(DataRange);
        if (clientAudio->MaximumChannels < NUDDC_CHANNELS) {
            return STATUS_NO_MATCH;
        }
        if (rateHz < clientAudio->MinimumSampleFrequency ||
            rateHz > clientAudio->MaximumSampleFrequency) {
            return STATUS_NO_MATCH;
        }
        /* Strictly prefer 32-bit (100% Zero-Copy Partial-MDL DMA) -> 24-bit packed -> 16-bit */
        chosenBits = 0UL;
        for (ULONG bits = 32UL; bits >= 16UL; bits -= 8UL) {
            if (clientAudio->MinimumBitsPerSample <= bits &&
                clientAudio->MaximumBitsPerSample >= bits) {
                chosenBits = bits;
                break;
            }
        }
        if (chosenBits == 0UL) {
            return STATUS_NO_MATCH;
        }
    }

    const ULONG cbRequired = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    *ResultantFormatLength = cbRequired;

    if (OutputBufferLength == 0UL) {
        return STATUS_BUFFER_OVERFLOW;
    }
    if (OutputBufferLength < cbRequired) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (ResultantFormat == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    FillWaveFormatExtensible(
        reinterpret_cast<PKSDATAFORMAT_WAVEFORMATEXTENSIBLE>(ResultantFormat),
        rateHz,
        chosenBits,
        chosenBits
    );
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS)
CMiniportWaveRT::NewStream(
    _Out_ PMINIPORTWAVERTSTREAM* Stream,
    _In_  PPORTWAVERTSTREAM      PortStream,
    _In_  ULONG                  Pin,
    _In_  BOOLEAN                Capture,
    _In_  PKSDATAFORMAT          DataFormat
)
{
    PAGED_CODE();

    if (Stream == NULL || PortStream == NULL || DataFormat == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *Stream = NULL;

    if (Pin != NUDDC_WAVE_PIN_HOST_SINK || Capture != FALSE) {
        return STATUS_INVALID_PARAMETER;
    }

    if (m_Adapter == NULL || m_Adapter->IsDeviceRemoved()) {
        return STATUS_DEVICE_REMOVED;
    }

    ULONG rateHz        = 0UL;
    ULONG containerBits = 0UL;
    ULONG validBits     = 0UL;
    NTSTATUS status = ValidateDataFormat(DataFormat, &rateHz, &containerBits, &validBits);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    CMiniportWaveRTStream* streamObj =
        new (POOL_FLAG_NON_PAGED, NUDDC_KS_TAG_OBJ) CMiniportWaveRTStream(NULL);
    if (streamObj == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    streamObj->AddRef();

    status = streamObj->Init(m_Adapter, this, PortStream, rateHz, containerBits, validBits);
    if (!NT_SUCCESS(status)) {
        streamObj->Release();
        return status;
    }

    *Stream = static_cast<PMINIPORTWAVERTSTREAM>(
        static_cast<PMINIPORTWAVERTSTREAMNOTIFICATION>(streamObj)
    );
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
CMiniportWaveRT::HandleProposeDataFormatCommon(
    PPCPROPERTY_REQUEST PropertyRequest,
    BOOLEAN             IsV2
)
{
    PAGED_CODE();

    if ((PropertyRequest->Verb & KSPROPERTY_TYPE_BASICSUPPORT) != 0UL) {
        if (PropertyRequest->Instance != NULL && PropertyRequest->InstanceSize >= sizeof(ULONG)) {
            if (*reinterpret_cast<const ULONG*>(PropertyRequest->Instance) != NUDDC_WAVE_PIN_HOST_SINK) {
                return STATUS_NOT_SUPPORTED;
            }
        }
        return NuddcPropertyHandlerBasicSupport(
            PropertyRequest,
            IsV2 ? (KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT)
                 : (KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_BASICSUPPORT),
            0xFFFFUL /* VT_ILLEGAL */
        );
    }

    if (PropertyRequest->Instance == NULL || PropertyRequest->InstanceSize < sizeof(ULONG)) {
        return STATUS_INVALID_PARAMETER;
    }

    if (*reinterpret_cast<const ULONG*>(PropertyRequest->Instance) != NUDDC_WAVE_PIN_HOST_SINK) {
        return STATUS_NOT_SUPPORTED;
    }

    if (!IsV2 && (PropertyRequest->Verb & KSPROPERTY_TYPE_SET) != 0UL) {
        /*
         * AudioEndpointBuilder / MMDevApi CKsFormatSupport::IsFormatSupported probes
         * Wave Pin 0 with a header-only 64-byte KSDATAFORMAT (no WAVEFORMATEX payload).
         * Return STATUS_BUFFER_TOO_SMALL / STATUS_INVALID_PARAMETER for incomplete structs
         * so MMDevApi falls through cleanly to DATARANGES.
         */
        if (PropertyRequest->ValueSize < kMinWaveFormatExSize) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        if (PropertyRequest->Value == NULL) {
            return STATUS_INVALID_PARAMETER;
        }
        const KSDATAFORMAT* proposed =
            reinterpret_cast<const KSDATAFORMAT*>(PropertyRequest->Value);
        if (proposed->FormatSize < kMinWaveFormatExSize ||
            proposed->FormatSize > PropertyRequest->ValueSize) {
            return STATUS_INVALID_PARAMETER;
        }
        ULONG rateHz        = 0UL;
        ULONG containerBits = 0UL;
        ULONG validBits     = 0UL;
        return ValidateDataFormat(
            reinterpret_cast<PKSDATAFORMAT>(PropertyRequest->Value),
            &rateHz,
            &containerBits,
            &validBits
        );
    }

    if ((PropertyRequest->Verb & KSPROPERTY_TYPE_GET) == 0UL) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    if (IsV2) {
        const ULONG kspPinTailSize =
            static_cast<ULONG>(sizeof(KSP_PIN) - RTL_SIZEOF_THROUGH_FIELD(KSP_PIN, Property));
        GUID    requestedMode = AUDIO_SIGNALPROCESSINGMODE_DEFAULT;
        BOOLEAN hasModeAttr   = FALSE;

        /* Parse optional KSMULTIPLE_ITEM attribute list immediately following KSP_PIN in Instance */
        if (PropertyRequest->InstanceSize > kspPinTailSize) {
            const ULONG attrRegionBytes = PropertyRequest->InstanceSize - kspPinTailSize;
            if (attrRegionBytes < sizeof(KSMULTIPLE_ITEM)) {
                return STATUS_INVALID_PARAMETER;
            }

            const KSMULTIPLE_ITEM* attrList = reinterpret_cast<const KSMULTIPLE_ITEM*>(
                reinterpret_cast<const UCHAR*>(PropertyRequest->Instance) + kspPinTailSize
            );
            if (attrList->Size < sizeof(KSMULTIPLE_ITEM) || attrList->Size > attrRegionBytes) {
                return STATUS_INVALID_PARAMETER;
            }

            ULONG offset = sizeof(KSMULTIPLE_ITEM);
            for (ULONG i = 0UL; i < attrList->Count; ++i) {
                if (offset > attrList->Size || (attrList->Size - offset) < sizeof(KSATTRIBUTE)) {
                    return STATUS_INVALID_PARAMETER;
                }

                const KSATTRIBUTE* attr = reinterpret_cast<const KSATTRIBUTE*>(
                    reinterpret_cast<const UCHAR*>(attrList) + offset
                );
                if (attr->Size < sizeof(KSATTRIBUTE) || attr->Size > (attrList->Size - offset)) {
                    return STATUS_INVALID_PARAMETER;
                }

                if (IsEqualGUIDAligned(attr->Attribute, KSATTRIBUTEID_AUDIOSIGNALPROCESSING_MODE)) {
                    if (attr->Size < sizeof(KSATTRIBUTE_AUDIOSIGNALPROCESSING_MODE)) {
                        return STATUS_INVALID_PARAMETER;
                    }
                    const KSATTRIBUTE_AUDIOSIGNALPROCESSING_MODE* modeAttr =
                        reinterpret_cast<const KSATTRIBUTE_AUDIOSIGNALPROCESSING_MODE*>(attr);
                    requestedMode = modeAttr->SignalProcessingMode;
                    hasModeAttr   = TRUE;
                }

                if ((i + 1UL) < attrList->Count) {
                    ULONG alignedSize = 0UL;
                    if (!NT_SUCCESS(RtlULongAdd(attr->Size, FILE_QUAD_ALIGNMENT, &alignedSize))) {
                        return STATUS_INVALID_PARAMETER;
                    }
                    alignedSize &= ~static_cast<ULONG>(FILE_QUAD_ALIGNMENT);
                    if (!NT_SUCCESS(RtlULongAdd(offset, alignedSize, &offset))) {
                        return STATUS_INVALID_PARAMETER;
                    }
                }
            }
        }

        if (hasModeAttr &&
            !IsEqualGUIDAligned(requestedMode, AUDIO_SIGNALPROCESSINGMODE_DEFAULT) &&
            !IsEqualGUIDAligned(requestedMode, AUDIO_SIGNALPROCESSINGMODE_RAW)) {
            return STATUS_NOT_SUPPORTED;
        }
    }

    const ULONG cbNeeded = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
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

    ULONG defaultRate = 48000UL;
    if ((m_SupportedRatesMask & NUDDC_RATE_BIT_48000) == 0UL) {
        for (ULONG i = 0UL; i < ARRAYSIZE(g_V1DiscreteRates); ++i) {
            if ((m_SupportedRatesMask & g_V1DiscreteRates[i].RateBit) != 0UL) {
                defaultRate = g_V1DiscreteRates[i].RateHz;
                break;
            }
        }
    }

    FillWaveFormatExtensible(
        reinterpret_cast<PKSDATAFORMAT_WAVEFORMATEXTENSIBLE>(PropertyRequest->Value),
        defaultRate,
        32UL,
        32UL
    );
    PropertyRequest->ValueSize = cbNeeded;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
CMiniportWaveRT::PropertyHandlerWaveFilter(
    PPCPROPERTY_REQUEST PropertyRequest
)
{
    PAGED_CODE();

    if (PropertyRequest == NULL ||
        PropertyRequest->MajorTarget == NULL ||
        PropertyRequest->PropertyItem == NULL ||
        PropertyRequest->PropertyItem->Set == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    CMiniportWaveRT* self = static_cast<CMiniportWaveRT*>(
        static_cast<PMINIPORTWAVERT>(PropertyRequest->MajorTarget)
    );

    if (IsEqualGUIDAligned(*PropertyRequest->PropertyItem->Set, KSPROPSETID_Pin)) {
        const ULONG propId = PropertyRequest->PropertyItem->Id;
        if (propId == KSPROPERTY_PIN_PROPOSEDATAFORMAT ||
            propId == KSPROPERTY_PIN_PROPOSEDATAFORMAT2) {
            return self->HandleProposeDataFormatCommon(
                PropertyRequest,
                (propId == KSPROPERTY_PIN_PROPOSEDATAFORMAT2) ? TRUE : FALSE
            );
        }
    }

    return STATUS_NOT_SUPPORTED;
}

#pragma code_seg()
