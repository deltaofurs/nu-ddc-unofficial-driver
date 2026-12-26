/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * mintopo.h - Minimal 2-pin direct-wired Topology miniport declaration.
 *
 * Exposes zero hardware Volume/Mute nodes so NU-DDC Feature Unit 10 remains
 * untouched at 0.00 dB / Unmute (bit-perfect), while Windows Audio Engine
 * supplies software volume in Shared mode. Implements KSPROPERTY_JACK_DESCRIPTION
 * and KSPROPERTY_JACK_DESCRIPTION2 on the KSNODETYPE_SPEAKER bridge pin.
 */
#pragma once

#include "precomp.h"

class CMiniportTopology
    : public IMiniportTopology
    , public CUnknown
{
public:
    DECLARE_STD_UNKNOWN();

    explicit CMiniportTopology(_In_opt_ PUNKNOWN OuterUnknown);
    ~CMiniportTopology() override;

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

    /* IMiniportTopology methods */
    STDMETHODIMP_(NTSTATUS) Init(
        _In_ PUNKNOWN      UnknownAdapter,
        _In_ PRESOURCELIST ResourceList,
        _In_ PPORTTOPOLOGY Port
    ) override;

    /* Filter-level KS jack property handler */
    _IRQL_requires_(PASSIVE_LEVEL)
    static NTSTATUS PropertyHandlerTopoFilter(
        _In_ PPCPROPERTY_REQUEST PropertyRequest
    );

private:
    PNUDDC_KS_ADAPTER m_Adapter;
    PPORTTOPOLOGY     m_Port;
};
