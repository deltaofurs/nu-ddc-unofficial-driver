/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * uac2_ctrl.h - UAC2 EP0 Control Transfers (PASSIVE_LEVEL only).
 *
 * Strictly addresses Interface 0 (AC: Clock Selector 40, Clock Source 41,
 * Feature Unit 10) and Interface 1 (AS OUT: Alt 0 / Alt 1).
 * Interface 2 (XMOS DFU) is NEVER touched.
 */
#pragma once

#include "driver.h"

/* UAC2 Class-Specific Request Codes */
#define NUDDC_UAC2_REQ_CUR                 0x01U
#define NUDDC_UAC2_REQ_RANGE               0x02U

/* Clock Source / Selector Control Selectors */
#define NUDDC_UAC2_CS_SAM_FREQ_CTRL        0x01U
#define NUDDC_UAC2_CS_CLOCK_VALID_CTRL     0x02U
#define NUDDC_UAC2_CX_CLOCK_SELECTOR_CTRL  0x01U

/* Feature Unit Control Selectors */
#define NUDDC_UAC2_FU_MUTE_CTRL            0x01U
#define NUDDC_UAC2_FU_VOLUME_CTRL          0x02U

_IRQL_requires_(PASSIVE_LEVEL)
__declspec(noinline)
BOOLEAN
NuddcWaitHwAbortableMs(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t WaitMs
);

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcCtrlClearActivePipes(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcCtrlInitDeviceWithRetry(
    _In_      PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_      BOOLEAN IsResume,
    _Out_opt_ PBOOLEAN OutAborted
);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcCtrlSelectAsAltSetting(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint8_t AltSetting,
    _In_opt_ const NUDDC_ALT_CAP* ExpectedAltCap
);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcCtrlSetSampleRateAndSelectAlt(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t SampleRateHz,
    _In_ const NUDDC_ALT_CAP* TargetAltCap,
    _In_ BOOLEAN SelectActiveAlt
);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcCtrlVerifyClockValid(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t RateHz,
    _Out_ PBOOLEAN IsValid
);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcCtrlEnsureClockAndAlt(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t SampleRateHz,
    _In_ const NUDDC_ALT_CAP* TargetAltCap,
    _In_ BOOLEAN SelectActiveAlt
);
