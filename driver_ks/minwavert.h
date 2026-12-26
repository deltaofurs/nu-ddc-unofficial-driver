/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * minwavert.h - PortCls WaveRT miniport filter declaration for nuddc_ks.sys.
 *
 * Exposes discrete v1 PCM sample rates (44.1-384 kHz, 2ch, 32-bit container)
 * filtered strictly by parent nuddc_drv.sys Caps.SupportedRatesMask with
 * KSDATARANGE_ATTRIBUTES + KSATTRIBUTEID_AUDIOSIGNALPROCESSING_MODE, plus
 * IMiniportAudioSignalProcessing (DEFAULT + RAW) and PROPOSEDATAFORMAT /
 * PROPOSEDATAFORMAT2.
 */
#pragma once

#include "precomp.h"

#define NUDDC_MAX_DISCRETE_RATES 8U

class CMiniportWaveRT
    : public IMiniportWaveRT
    , public IMiniportAudioSignalProcessing
    , public CUnknown
{
public:
    DECLARE_STD_UNKNOWN();

    explicit CMiniportWaveRT(_In_opt_ PUNKNOWN OuterUnknown);
    ~CMiniportWaveRT() override;

    /* IMiniport methods */
    STDMETHODIMP_(NTSTATUS) GetDescription(
        _Out_ PPCFILTER_DESCRIPTOR* Description
    ) override;

    STDMETHODIMP_(NTSTATUS) DataRangeIntersection(
        _In_ ULONG        PinId,
        _In_ PKSDATARANGE DataRange,
        _In_ PKSDATARANGE MatchingDataRange,
        _In_ ULONG        OutputBufferLength,
        _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
        _Out_ PULONG      ResultantFormatLength
    ) override;

    /* IMiniportWaveRT methods */
    STDMETHODIMP_(NTSTATUS) Init(
        _In_ PUNKNOWN      UnknownAdapter,
        _In_ PRESOURCELIST ResourceList,
        _In_ PPORTWAVERT   Port
    ) override;

    STDMETHODIMP_(NTSTATUS) NewStream(
        _Out_ PMINIPORTWAVERTSTREAM* Stream,
        _In_  PPORTWAVERTSTREAM      PortStream,
        _In_  ULONG                  Pin,
        _In_  BOOLEAN                Capture,
        _In_  PKSDATAFORMAT          DataFormat
    ) override;

    STDMETHODIMP_(NTSTATUS) GetDeviceDescription(
        _Out_ PDEVICE_DESCRIPTION DeviceDescription
    ) override;

    /* IMiniportAudioSignalProcessing methods */
    STDMETHODIMP_(NTSTATUS) GetModes(
        _In_                                        ULONG  Pin,
        _Out_writes_opt_(*NumSignalProcessingModes) GUID*  SignalProcessingModes,
        _Inout_                                     ULONG* NumSignalProcessingModes
    ) override;

    /* Format validation & helpers shared with CMiniportWaveRTStream */
    _IRQL_requires_(PASSIVE_LEVEL)
    NTSTATUS ValidateDataFormat(
        _In_  PKSDATAFORMAT DataFormat,
        _Out_ PULONG        OutSampleRateHz,
        _Out_ PULONG        OutContainerBitsPerSample,
        _Out_ PULONG        OutValidBitsPerSample
    ) const;

    _IRQL_requires_(PASSIVE_LEVEL)
    ULONG GetDefaultProposedRateHz() const;

    static ULONG RateHzToBit(_In_ ULONG RateHz);

    static VOID FillWaveFormatExtensible(
        _Out_ PKSDATAFORMAT_WAVEFORMATEXTENSIBLE OutFormat,
        _In_  ULONG                              SampleRateHz,
        _In_  ULONG                              ContainerBitsPerSample,
        _In_  ULONG                              ValidBitsPerSample
    );

    /* Filter-level KS property handler */
    _IRQL_requires_(PASSIVE_LEVEL)
    static NTSTATUS PropertyHandlerWaveFilter(
        _In_ PPCPROPERTY_REQUEST PropertyRequest
    );

private:
    _IRQL_requires_(PASSIVE_LEVEL)
    NTSTATUS HandleProposeDataFormat(
        _In_ PPCPROPERTY_REQUEST PropertyRequest
    );

    _IRQL_requires_(PASSIVE_LEVEL)
    NTSTATUS HandleProposeDataFormat2(
        _In_ PPCPROPERTY_REQUEST PropertyRequest
    );

    _IRQL_requires_(PASSIVE_LEVEL)
    VOID BuildDynamicDescriptors();

    PNUDDC_KS_ADAPTER   m_Adapter;
    PPORTWAVERT         m_Port;
    ULONG               m_SupportedRatesMask;
    ULONG               m_HostDataRangeCount;
    ULONG               m_HostDataRangePtrCount;
    KSDATARANGE_AUDIO   m_HostDataRanges[NUDDC_MAX_DISCRETE_RATES];
    PKSDATARANGE        m_HostDataRangePtrs[NUDDC_MAX_DISCRETE_RATES * 2U];
    PCPIN_DESCRIPTOR    m_PinDescriptors[2];
    PCFILTER_DESCRIPTOR m_FilterDescriptor;
};
