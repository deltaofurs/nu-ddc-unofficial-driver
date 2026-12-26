/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * uac2_desc.c - Retrieve USB Config Descriptor (Config Index 0) and populate
 * NUDDC_UAC2_DESC_INFO and NUDDC_CAPS_OUT.
 */
#include "precomp.h"
#include "trace.h"
#include "uac2_desc.h"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, NuddcDescFetchAndParse)
#endif

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcDescFetchAndParse(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    NTSTATUS                status;
    USHORT                  configDescLen = 0;
    PUCHAR                  configDescBuf = NULL;
    NUDDC_DESC_PARSE_STATUS parseStatus;
    uint32_t                i;

    PAGED_CODE();

    WdfUsbTargetDeviceGetDeviceDescriptor(DevCtx->UsbDevice, &DevCtx->UsbDeviceDesc);

    /*
     * Quirk #1 (device_profile.md): NU-DDC declares bNumConfigurations=2, but
     * Config Index 0 (bConfigurationValue=1, 231 bytes) is the sole real config.
     * WdfUsbTargetDeviceRetrieveConfigDescriptor always retrieves Config Index 0.
     */
    status = WdfUsbTargetDeviceRetrieveConfigDescriptor(
        DevCtx->UsbDevice,
        NULL,
        &configDescLen
    );
    if (status != STATUS_BUFFER_TOO_SMALL || configDescLen < 9U) {
        NUDDC_LOG_ERR("RetrieveConfigDescriptor size query failed: 0x%08X (len=%u)",
            status, (unsigned)configDescLen);
        return NT_SUCCESS(status) ? STATUS_DEVICE_DATA_ERROR : status;
    }

    configDescBuf = (PUCHAR)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)configDescLen,
        NUDDC_POOL_TAG_DESC
    );
    if (configDescBuf == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = WdfUsbTargetDeviceRetrieveConfigDescriptor(
        DevCtx->UsbDevice,
        configDescBuf,
        &configDescLen
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("RetrieveConfigDescriptor data fetch failed: 0x%08X", status);
        ExFreePoolWithTag(configDescBuf, NUDDC_POOL_TAG_DESC);
        return status;
    }

    parseStatus = NuddcParseUac2ConfigDescriptor(
        configDescBuf,
        (uint32_t)configDescLen,
        &DevCtx->DescInfo
    );

    ExFreePoolWithTag(configDescBuf, NUDDC_POOL_TAG_DESC);
    configDescBuf = NULL;

    if (parseStatus != NUDDC_DESC_OK) {
        NUDDC_LOG_ERR("UAC2 Config Descriptor parse failed: err=%d (len=%u)",
            (int)parseStatus, (unsigned)configDescLen);
        return STATUS_DEVICE_DATA_ERROR;
    }

    if (DevCtx->DescInfo.ClockSourceId == 0U) {
        NUDDC_LOG_ERR("UAC2 Config Descriptor missing Clock Source ID");
        return STATUS_DEVICE_DATA_ERROR;
    }

    /* Populate cached NUDDC_CAPS_OUT */
    RtlZeroMemory(&DevCtx->Caps, sizeof(DevCtx->Caps));
    DevCtx->Caps.AbiVersion         = NUDDC_ABI_VERSION;
    DevCtx->Caps.VendorId           = DevCtx->UsbDeviceDesc.idVendor;
    DevCtx->Caps.ProductId          = DevCtx->UsbDeviceDesc.idProduct;
    DevCtx->Caps.BcdDevice          = DevCtx->UsbDeviceDesc.bcdDevice;
    DevCtx->Caps.AcInterfaceNumber  = DevCtx->DescInfo.AcInterfaceNumber;
    DevCtx->Caps.ClockSourceId      = DevCtx->DescInfo.ClockSourceId;
    DevCtx->Caps.ClockSelectorId    = DevCtx->DescInfo.ClockSelectorId;
    DevCtx->Caps.FeatureUnitId      = DevCtx->DescInfo.FeatureUnitId;
    DevCtx->Caps.DfuInterfaceNumber = (uint8_t)(DevCtx->DescInfo.HasDfuInterface
                                    ? DevCtx->DescInfo.DfuInterfaceNumber
                                    : 0xFFU);
    DevCtx->Caps.SupportedRatesMask = NUDDC_RATE_MASK_V1_ALL;
    DevCtx->Caps.AltCapCount        = DevCtx->DescInfo.AltCapCount;
    for (i = 0U; i < DevCtx->DescInfo.AltCapCount && i < NUDDC_MAX_ALT_CAPS; ++i) {
        DevCtx->Caps.AltCaps[i] = DevCtx->DescInfo.AltCaps[i];
    }

    DevCtx->Caps.FeaturesFlags = NUDDC_FEAT_V1_PCM_384K_MAX;
    if (DevCtx->DescInfo.DsdRawAltIndex >= 0) {
        DevCtx->Caps.FeaturesFlags |= NUDDC_FEAT_DSD_RAW_ALT_DETECTED;
    }
    if (DevCtx->Ks.WasapiChildEnabled) {
        DevCtx->Caps.FeaturesFlags |= NUDDC_FEAT_WASAPI_CHILD_ENABLED;
    }
    if (ReadAcquire(&DevCtx->Ks.KsChildConnected) != 0) {
        DevCtx->Caps.FeaturesFlags |= NUDDC_FEAT_WASAPI_KS_CONNECTED;
    }

    NUDDC_LOG_INFO(
        "Parsed UAC2: VID=%04X PID=%04X AC_IF=%u CS=%u CX=%u FU=%u AS_IF=%u Alts=%u DFU_IF=%u",
        DevCtx->Caps.VendorId,
        DevCtx->Caps.ProductId,
        DevCtx->Caps.AcInterfaceNumber,
        DevCtx->Caps.ClockSourceId,
        DevCtx->Caps.ClockSelectorId,
        DevCtx->Caps.FeatureUnitId,
        DevCtx->DescInfo.AsOutInterfaceNumber,
        DevCtx->Caps.AltCapCount,
        DevCtx->Caps.DfuInterfaceNumber
    );

    return STATUS_SUCCESS;
}
