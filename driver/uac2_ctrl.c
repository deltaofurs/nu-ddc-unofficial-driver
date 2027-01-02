/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * uac2_ctrl.c - UAC2 EP0 Control Transfers for WATERFALL NU-DDC (XMOS XU208).
 *
 * - Init guard: Clock Selector 40 == 1, Feature Unit 10 (Master/L/R) Unmute & 0.00 dB,
 *   Clock Source 41 RANGE query.
 * - Rate switch: IF 1 Alt 0 -> Clock Source 41 SET_CUR -> poll CS_CLOCK_VALID + readback
 *   (up to 200 ms) -> IF 1 Alt 1 + acquire EP 0x01 / EP 0x81 pipes.
 * - Strictly zero EP0 activity during playback (DebugEp0PollMs forced to 0).
 */
#include "precomp.h"
#include "trace.h"
#include "uac2_ctrl.h"
#include "stream_engine.h"
#include "stream_logic.h"

#define NUDDC_EP0_TIMEOUT_MS          500
#define NUDDC_EP0_MAX_RETRIES         1U
#define NUDDC_EP0_RETRY_WAIT_MS       10U
#define NUDDC_CLOCK_LOCK_MAX_POLLS    20U
#define NUDDC_CTRL_INIT_MAX_RETRIES   2U
#define NUDDC_CTRL_INIT_RETRY_WAIT_MS 25U

C_ASSERT((uint32_t)STATUS_DEVICE_REMOVED       == 0xC00002B6U);
C_ASSERT((uint32_t)STATUS_DEVICE_NOT_CONNECTED == 0xC000009DU);
C_ASSERT((uint32_t)STATUS_NO_SUCH_DEVICE       == 0xC000000EU);
C_ASSERT((uint32_t)STATUS_PORT_DISCONNECTED    == 0xC0000037U);
C_ASSERT((uint32_t)STATUS_IO_TIMEOUT           == 0xC00000B5U);

/*
 * Record any physical EP0 transfer that occurs while StreamState == RUNNING.
 * Called strictly from PAGE-resident EP0 transfer gates (zero hot-path / steady playback cost).
 */
static __forceinline void
NuddcCtrlNoteEp0TransferIfRunning(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    if (ReadAcquire(&DevCtx->StreamState) == (LONG)NUDDC_STATE_RUNNING) {
        (void)InterlockedIncrement(&DevCtx->StreamingEp0ControlCount);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcCtrlSendClassIf(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDF_USB_BMREQUEST_DIRECTION Direction,
    _In_ uint8_t Request,
    _In_ uint16_t Value,
    _In_ uint8_t EntityId,
    _Inout_updates_bytes_(BufferLength) PVOID Buffer,
    _In_ ULONG BufferLength,
    _Out_opt_ PULONG BytesTransferred
);

_IRQL_requires_(PASSIVE_LEVEL)
static __declspec(noinline) BOOLEAN
NuddcIsFatalDisconnectStatus(
    _In_ NTSTATUS Status
);

_IRQL_requires_(PASSIVE_LEVEL)
static __declspec(noinline) NTSTATUS
NuddcCheckFatalDisconnect(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ NTSTATUS Status
);

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcCtrlQuerySupportedRates(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);

_IRQL_requires_(PASSIVE_LEVEL)
static __declspec(noinline) NTSTATUS
NuddcCtrlInitTransferChecked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDF_USB_BMREQUEST_DIRECTION Direction,
    _In_ uint16_t Value,
    _In_ uint8_t EntityId,
    _Inout_updates_bytes_(ExpectedBytes) PVOID Buffer,
    _In_ ULONG ExpectedBytes,
    _Out_ PBOOLEAN OutHardAbort
);

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcCtrlInitDevice(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_  BOOLEAN IsResume,
    _Out_ uint8_t* OutVerifiedMask
);

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, NuddcIsFatalDisconnectStatus)
#pragma alloc_text(PAGE, NuddcCheckFatalDisconnect)
#pragma alloc_text(PAGE, NuddcWaitHwAbortableMs)
#pragma alloc_text(PAGE, NuddcCtrlClearActivePipes)
#pragma alloc_text(PAGE, NuddcCtrlSendClassIf)
#pragma alloc_text(PAGE, NuddcCtrlQuerySupportedRates)
#pragma alloc_text(PAGE, NuddcCtrlInitTransferChecked)
#pragma alloc_text(PAGE, NuddcCtrlInitDevice)
#pragma alloc_text(PAGE, NuddcCtrlInitDeviceWithRetry)
#pragma alloc_text(PAGE, NuddcCtrlSelectAsAltSetting)
#pragma alloc_text(PAGE, NuddcCtrlVerifyClockValid)
#pragma alloc_text(PAGE, NuddcCtrlSetSampleRateAndSelectAlt)
#pragma alloc_text(PAGE, NuddcCtrlEnsureClockAndAlt)
#endif

_IRQL_requires_(PASSIVE_LEVEL)
static __declspec(noinline) BOOLEAN
NuddcIsFatalDisconnectStatus(
    _In_ NTSTATUS Status
)
{
    PAGED_CODE();
    return (NuddcIsFatalDisconnectNtStatus((int32_t)Status) != 0) ? TRUE : FALSE;
}

_IRQL_requires_(PASSIVE_LEVEL)
static __declspec(noinline) NTSTATUS
NuddcCheckFatalDisconnect(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ NTSTATUS Status
)
{
    PAGED_CODE();

    if (NuddcIsFatalDisconnectStatus(Status)) {
        return Status;
    }
    if (ReadAcquire(&DevCtx->HardwarePresent) == 0) {
        return STATUS_DEVICE_REMOVED;
    }
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
__declspec(noinline)
BOOLEAN
NuddcWaitHwAbortableMs(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t WaitMs
)
{
    LARGE_INTEGER waitInterval;
    NTSTATUS      waitStatus;

    PAGED_CODE();

    waitInterval.QuadPart = -((LONGLONG)WaitMs) * 10000LL; /* Relative wait in 100 ns units */
    waitStatus = KeWaitForSingleObject(
        &DevCtx->HwAbortEvent,
        Executive,
        KernelMode,
        FALSE,
        &waitInterval
    );
    return (waitStatus == STATUS_SUCCESS) ? TRUE : FALSE;
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcCtrlClearActivePipes(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PAGED_CODE();

    DevCtx->CurrentAsAltSetting = 0U;
    DevCtx->OutIsochPipe        = NULL;
    DevCtx->FbIsochPipe         = NULL;
    DevCtx->OutPipeHandle       = NULL;
    DevCtx->OutIoTarget         = NULL;
    DevCtx->FbPipeHandle        = NULL;
    DevCtx->FbIoTarget          = NULL;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcCtrlSendClassIf(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDF_USB_BMREQUEST_DIRECTION Direction,
    _In_ uint8_t Request,
    _In_ uint16_t Value,
    _In_ uint8_t EntityId,
    _Inout_updates_bytes_(BufferLength) PVOID Buffer,
    _In_ ULONG BufferLength,
    _Out_opt_ PULONG BytesTransferred
)
{
    WDF_USB_CONTROL_SETUP_PACKET setupPacket;
    WDF_REQUEST_SEND_OPTIONS     sendOpts;
    WDF_MEMORY_DESCRIPTOR        memDesc;
    uint16_t                     wIndex;
    ULONG                        transferred = 0;
    NTSTATUS                     status = STATUS_DEVICE_REMOVED;
    uint32_t                     attempt;

    PAGED_CODE();

    if (BytesTransferred != NULL) {
        *BytesTransferred = 0UL;
    }

    if (ReadAcquire(&DevCtx->HardwarePresent) == 0 || DevCtx->UsbDevice == NULL) {
        return STATUS_DEVICE_REMOVED;
    }

    wIndex = (uint16_t)(((uint16_t)EntityId << 8) | (uint16_t)DevCtx->DescInfo.AcInterfaceNumber);

    WDF_USB_CONTROL_SETUP_PACKET_INIT_CLASS(
        &setupPacket,
        Direction,
        BmRequestToInterface,
        Request,
        Value,
        wIndex
    );

    WDF_REQUEST_SEND_OPTIONS_INIT(&sendOpts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&sendOpts, WDF_REL_TIMEOUT_IN_MS(NUDDC_EP0_TIMEOUT_MS));

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&memDesc, Buffer, BufferLength);

    /*
     * R5-K1: Centralized bounded 1x retry (10 ms HwAbortEvent-interruptible wait)
     * on transient non-disconnect EP0 errors while hardware remains present.
     */
    for (attempt = 0U; attempt <= NUDDC_EP0_MAX_RETRIES; ++attempt) {
        if (ReadAcquire(&DevCtx->HardwarePresent) == 0) {
            status      = STATUS_DEVICE_REMOVED;
            transferred = 0;
            break;
        }

        transferred = 0;
        NuddcCtrlNoteEp0TransferIfRunning(DevCtx);
        status = WdfUsbTargetDeviceSendControlTransferSynchronously(
            DevCtx->UsbDevice,
            WDF_NO_HANDLE,
            &sendOpts,
            &setupPacket,
            &memDesc,
            &transferred
        );

        if (NuddcShouldRetryTransientEp0(
                (int32_t)status,
                (ReadAcquire(&DevCtx->HardwarePresent) != 0) ? 1U : 0U,
                attempt,
                NUDDC_EP0_MAX_RETRIES) == 0) {
            break;
        }

        if (NuddcWaitHwAbortableMs(DevCtx, NUDDC_EP0_RETRY_WAIT_MS)) {
            status      = STATUS_DEVICE_REMOVED;
            transferred = 0;
            break;
        }
    }

    if (BytesTransferred != NULL) {
        *BytesTransferred = transferred;
    }

    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcCtrlQuerySupportedRates(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    /* UAC2 Layout 3 RANGE block: uint16 wNumSubRanges + N * (dMIN, dMAX, dRES) */
    uint8_t  buf[2 + 16 * 12];
    ULONG    transferred = 0;
    NTSTATUS status;
    uint32_t mask = 0U;

    static const uint32_t kCandidateRates[] = {
        44100U, 48000U, 88200U, 96000U,
        176400U, 192000U, 352800U, 384000U,
        705600U, 768000U
    };

    PAGED_CODE();

    NuddcZeroMemScalar(buf, sizeof(buf));
    status = NuddcCtrlSendClassIf(
        DevCtx,
        BmRequestDeviceToHost,
        NUDDC_UAC2_REQ_RANGE,
        (uint16_t)(NUDDC_UAC2_CS_SAM_FREQ_CTRL << 8),
        DevCtx->DescInfo.ClockSourceId,
        buf,
        (ULONG)sizeof(buf),
        &transferred
    );

    {
        NTSTATUS discStatus = NuddcCheckFatalDisconnect(DevCtx, status);
        if (!NT_SUCCESS(discStatus)) {
            NUDDC_LOG_WARN("Clock Source %u RANGE query aborted on disconnect (0x%08X)",
                DevCtx->DescInfo.ClockSourceId, status);
            return discStatus;
        }
    }

    if (!NT_SUCCESS(status) || transferred < 2U) {
        NUDDC_LOG_WARN("Clock Source %u RANGE query failed (0x%08X, len=%lu); using v1 default mask",
            DevCtx->DescInfo.ClockSourceId, status, transferred);
        DevCtx->Caps.SupportedRatesMask = NUDDC_RATE_MASK_V1_ALL;
        return STATUS_SUCCESS;
    }

    {
        uint16_t numSubRanges;
        uint32_t maxSub;
        uint32_t count;
        uint32_t sIdx;
        uint32_t rIdx;

        if (transferred > (ULONG)sizeof(buf)) {
            transferred = (ULONG)sizeof(buf);
        }
        numSubRanges = NuddcReadLe16(buf);
        maxSub       = (transferred - 2U) / 12U;
        count        = ((uint32_t)numSubRanges < maxSub) ? (uint32_t)numSubRanges : maxSub;

        for (sIdx = 0U; sIdx < count; ++sIdx) {
            const uint8_t* entry = buf + 2U + (sIdx * 12U);
            uint32_t dMin = NuddcReadLe32(entry + 0U);
            uint32_t dMax = NuddcReadLe32(entry + 4U);
            uint32_t dRes = NuddcReadLe32(entry + 8U);

            for (rIdx = 0U; rIdx < ARRAYSIZE(kCandidateRates); ++rIdx) {
                uint32_t rate = kCandidateRates[rIdx];
                if (rate >= dMin && rate <= dMax) {
                    if (dRes == 0U || ((rate - dMin) % dRes) == 0U) {
                        mask |= NuddcKernelSampleRateToBit(rate);
                    }
                }
            }
        }
    }

    if ((mask & NUDDC_RATE_MASK_V1_ALL) != 0U) {
        DevCtx->Caps.SupportedRatesMask = mask;
    } else {
        DevCtx->Caps.SupportedRatesMask = NUDDC_RATE_MASK_V1_ALL;
    }

    NUDDC_LOG_INFO("Clock Source %u SupportedRatesMask=0x%08X",
        DevCtx->DescInfo.ClockSourceId, DevCtx->Caps.SupportedRatesMask);
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
static __declspec(noinline) NTSTATUS
NuddcCtrlInitTransferChecked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDF_USB_BMREQUEST_DIRECTION Direction,
    _In_ uint16_t Value,
    _In_ uint8_t EntityId,
    _Inout_updates_bytes_(ExpectedBytes) PVOID Buffer,
    _In_ ULONG ExpectedBytes,
    _Out_ PBOOLEAN OutHardAbort
)
{
    ULONG    xfer = 0;
    NTSTATUS status;
    NTSTATUS discStatus;

    PAGED_CODE();
    *OutHardAbort = FALSE;

    status = NuddcCtrlSendClassIf(
        DevCtx,
        Direction,
        NUDDC_UAC2_REQ_CUR,
        Value,
        EntityId,
        Buffer,
        ExpectedBytes,
        &xfer
    );
    discStatus = NuddcCheckFatalDisconnect(DevCtx, status);
    if (!NT_SUCCESS(discStatus)) {
        *OutHardAbort = TRUE;
        return discStatus;
    }
    if (status == STATUS_IO_TIMEOUT) {
        *OutHardAbort = TRUE;
        return STATUS_IO_TIMEOUT;
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (xfer != ExpectedBytes) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcCtrlInitDevice(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_  BOOLEAN IsResume,
    _Out_ uint8_t* OutVerifiedMask
)
{
    NTSTATUS status;
    NTSTATUS cxErr        = STATUS_SUCCESS;
    NTSTATUS fuErr        = STATUS_SUCCESS;
    uint8_t  verifiedMask = 0U;

    PAGED_CODE();
    *OutVerifiedMask = 0U;

    if (ReadAcquire(&DevCtx->HardwarePresent) == 0) {
        return STATUS_DEVICE_REMOVED;
    }

    /* 1. Verify Clock Selector 40 selects input pin 1 (Clock Source 41) */
    if (DevCtx->DescInfo.ClockSelectorId != 0U &&
        (DevCtx->DescInfo.ClockSelectorControls & 0x03U) != 0U) {
        uint8_t selPin    = 0U;
        BOOLEAN hardAbort = FALSE;
        status = NuddcCtrlInitTransferChecked(
            DevCtx,
            BmRequestDeviceToHost,
            (uint16_t)(NUDDC_UAC2_CX_CLOCK_SELECTOR_CTRL << 8),
            DevCtx->DescInfo.ClockSelectorId,
            &selPin,
            (ULONG)sizeof(selPin),
            &hardAbort
        );
        if (hardAbort) {
            return status;
        }
        if (NT_SUCCESS(status)) {
            if (selPin != 1U) {
                if ((DevCtx->DescInfo.ClockSelectorControls & 0x03U) == 0x03U) {
                    uint8_t pin1 = 1U;
                    NUDDC_LOG_WARN("Clock Selector %u was pin %u; forcing pin 1",
                        DevCtx->DescInfo.ClockSelectorId, selPin);
                    status = NuddcCtrlInitTransferChecked(
                        DevCtx,
                        BmRequestHostToDevice,
                        (uint16_t)(NUDDC_UAC2_CX_CLOCK_SELECTOR_CTRL << 8),
                        DevCtx->DescInfo.ClockSelectorId,
                        &pin1,
                        (ULONG)sizeof(pin1),
                        &hardAbort
                    );
                    if (hardAbort) {
                        return status;
                    }
                    if (!NT_SUCCESS(status)) {
                        cxErr = status;
                        NUDDC_LOG_WARN("Clock Selector %u SET_CUR(pin 1) failed: 0x%08X",
                            DevCtx->DescInfo.ClockSelectorId, status);
                    }
                } else {
                    NUDDC_LOG_WARN("Clock Selector %u is read-only at pin %u",
                        DevCtx->DescInfo.ClockSelectorId, selPin);
                }
            }
            if (NT_SUCCESS(cxErr)) {
                verifiedMask |= NUDDC_INIT_MASK_CX;
            }
        } else {
            cxErr = status;
            NUDDC_LOG_WARN("Clock Selector %u GET_CUR failed: 0x%08X",
                DevCtx->DescInfo.ClockSelectorId, status);
        }
    }

    /* 2. Query Clock Source 41 supported sample rates */
    status = NuddcCtrlQuerySupportedRates(DevCtx);
    {
        NTSTATUS discStatus = NuddcCheckFatalDisconnect(DevCtx, status);
        if (!NT_SUCCESS(discStatus)) {
            return discStatus;
        }
    }

    /*
     * 3. Feature Unit 10 bit-perfect protection (Master/L/R):
     *    Ensure Mute == 0 (Unmute) and Volume == 0x0000 (0.00 dB) once at init.
     *    Never touched again during streaming.
     */
    DevCtx->Caps.FuInitNormalized = 0U;
    if (DevCtx->DescInfo.FeatureUnitId != 0U) {
        uint8_t maxCh       = DevCtx->DescInfo.FeatureUnitChannels;
        uint8_t ch;
        BOOLEAN allOk       = TRUE;
        BOOLEAN fuHasRwCtrl = FALSE;

        if (maxCh > 2U) {
            maxCh = 2U;
        }

        for (ch = 0U; ch <= maxCh; ++ch) {
            uint32_t ctrl      = DevCtx->DescInfo.FeatureUnitControls[ch];
            BOOLEAN  hardAbort = FALSE;

            /* Mute control bits [1:0]: 0x03 = Read/Write */
            if ((ctrl & 0x03U) == 0x03U) {
                uint8_t mute = 0U;
                fuHasRwCtrl = TRUE;
                status = NuddcCtrlInitTransferChecked(
                    DevCtx,
                    BmRequestDeviceToHost,
                    (uint16_t)((NUDDC_UAC2_FU_MUTE_CTRL << 8) | ch),
                    DevCtx->DescInfo.FeatureUnitId,
                    &mute,
                    (ULONG)sizeof(mute),
                    &hardAbort
                );
                if (hardAbort) {
                    return status;
                }
                if (NT_SUCCESS(status)) {
                    if (mute != 0U) {
                        uint8_t unmute = 0U;
                        status = NuddcCtrlInitTransferChecked(
                            DevCtx,
                            BmRequestHostToDevice,
                            (uint16_t)((NUDDC_UAC2_FU_MUTE_CTRL << 8) | ch),
                            DevCtx->DescInfo.FeatureUnitId,
                            &unmute,
                            (ULONG)sizeof(unmute),
                            &hardAbort
                        );
                        if (hardAbort) {
                            return status;
                        }
                        if (NT_SUCCESS(status)) {
                            DevCtx->Caps.FuInitNormalized |= NUDDC_FU_NORM_UNMUTED;
                        } else {
                            allOk = FALSE;
                            if (NT_SUCCESS(fuErr)) {
                                fuErr = status;
                            }
                        }
                    }
                } else {
                    allOk = FALSE;
                    if (NT_SUCCESS(fuErr)) {
                        fuErr = status;
                    }
                }
            }

            /* Volume control bits [3:2]: 0x0C = Read/Write */
            if ((ctrl & 0x0CU) == 0x0CU) {
                int16_t vol = 0;
                fuHasRwCtrl = TRUE;
                status = NuddcCtrlInitTransferChecked(
                    DevCtx,
                    BmRequestDeviceToHost,
                    (uint16_t)((NUDDC_UAC2_FU_VOLUME_CTRL << 8) | ch),
                    DevCtx->DescInfo.FeatureUnitId,
                    &vol,
                    (ULONG)sizeof(vol),
                    &hardAbort
                );
                if (hardAbort) {
                    return status;
                }
                if (NT_SUCCESS(status)) {
                    if (vol != 0) {
                        int16_t zeroDb = 0;
                        status = NuddcCtrlInitTransferChecked(
                            DevCtx,
                            BmRequestHostToDevice,
                            (uint16_t)((NUDDC_UAC2_FU_VOLUME_CTRL << 8) | ch),
                            DevCtx->DescInfo.FeatureUnitId,
                            &zeroDb,
                            (ULONG)sizeof(zeroDb),
                            &hardAbort
                        );
                        if (hardAbort) {
                            return status;
                        }
                        if (NT_SUCCESS(status)) {
                            DevCtx->Caps.FuInitNormalized |= NUDDC_FU_NORM_VOL_RESET_0DB;
                        } else {
                            allOk = FALSE;
                            if (NT_SUCCESS(fuErr)) {
                                fuErr = status;
                            }
                        }
                    }
                } else {
                    allOk = FALSE;
                    if (NT_SUCCESS(fuErr)) {
                        fuErr = status;
                    }
                }
            }
        }

        if (allOk) {
            DevCtx->Caps.FuInitNormalized |= NUDDC_FU_NORM_VERIFIED_OK;
            if (fuHasRwCtrl) {
                verifiedMask |= NUDDC_INIT_MASK_FU;
            }
        }
        NUDDC_LOG_INFO("Feature Unit %u init check: FuInitNormalized=0x%02X",
            DevCtx->DescInfo.FeatureUnitId, DevCtx->Caps.FuInitNormalized);
    }

    *OutVerifiedMask = verifiedMask;
    return (NTSTATUS)NuddcResolveCtrlInitStatus(
        (int32_t)cxErr,
        (int32_t)fuErr,
        DevCtx->InitBaselineMask,
        IsResume ? 1U : 0U
    );
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcCtrlInitDeviceWithRetry(
    _In_      PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_      BOOLEAN IsResume,
    _Out_opt_ PBOOLEAN OutAborted
)
{
    NTSTATUS status       = STATUS_DEVICE_REMOVED;
    uint8_t  verifiedMask = 0U;
    BOOLEAN  aborted      = FALSE;
    uint32_t attempt;

    PAGED_CODE();

    for (attempt = 0U; attempt <= NUDDC_CTRL_INIT_MAX_RETRIES; ++attempt) {
        if (ReadAcquire(&DevCtx->HardwarePresent) == 0) {
            status = STATUS_DEVICE_REMOVED;
            break;
        }
        verifiedMask = 0U;
        status = NuddcCtrlInitDevice(DevCtx, IsResume, &verifiedMask);
        if (NuddcShouldRetryD0ResumeInit(
                (int32_t)status,
                (ReadAcquire(&DevCtx->HardwarePresent) != 0) ? 1U : 0U,
                attempt,
                NUDDC_CTRL_INIT_MAX_RETRIES) == 0) {
            break;
        }
        if (NuddcWaitHwAbortableMs(DevCtx, NUDDC_CTRL_INIT_RETRY_WAIT_MS)) {
            status  = STATUS_DEVICE_REMOVED;
            aborted = TRUE;
            break;
        }
    }

    if (OutAborted != NULL) {
        *OutAborted = aborted;
    }

    if (!IsResume) {
        DevCtx->InitBaselineMask = verifiedMask;
        if (!NT_SUCCESS(status) &&
            !aborted &&
            status != STATUS_IO_TIMEOUT &&
            !NuddcIsFatalDisconnectStatus(status) &&
            ReadAcquire(&DevCtx->HardwarePresent) != 0) {
            NUDDC_LOG_WARN("UAC2 init non-fatal control error (0x%08X); continuing with baselineMask=0x%02X",
                status, (unsigned)verifiedMask);
            return STATUS_SUCCESS;
        }
    }

    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcCtrlSelectAsAltSetting(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint8_t AltSetting,
    _In_opt_ const NUDDC_ALT_CAP* ExpectedAltCap
)
{
    WDF_USB_INTERFACE_SELECT_SETTING_PARAMS selectParams;
    NTSTATUS status;

    PAGED_CODE();

    if (DevCtx->AsOutInterface == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    WDF_USB_INTERFACE_SELECT_SETTING_PARAMS_INIT_SETTING(&selectParams, AltSetting);

    NuddcCtrlNoteEp0TransferIfRunning(DevCtx);
    status = WdfUsbInterfaceSelectSetting(
        DevCtx->AsOutInterface,
        WDF_NO_OBJECT_ATTRIBUTES,
        &selectParams
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("SelectSetting IF %u Alt %u failed: 0x%08X",
            DevCtx->DescInfo.AsOutInterfaceNumber, AltSetting, status);
        return status;
    }

    NuddcCtrlClearActivePipes(DevCtx);
    DevCtx->CurrentAsAltSetting = AltSetting;

    if (AltSetting == 0U) {
        return STATUS_SUCCESS;
    }

    /* Acquire EP 0x01 (OUT) and EP 0x81 (Feedback IN) pipes for active Alt setting */
    {
        BYTE numPipes = WdfUsbInterfaceGetNumConfiguredPipes(DevCtx->AsOutInterface);
        BYTE idx;

        for (idx = 0; idx < numPipes; ++idx) {
            WDF_USB_PIPE_INFORMATION pipeInfo;
            WDFUSBPIPE               pipe;

            WDF_USB_PIPE_INFORMATION_INIT(&pipeInfo);
            pipe = WdfUsbInterfaceGetConfiguredPipe(DevCtx->AsOutInterface, idx, &pipeInfo);
            if (pipe == NULL) {
                continue;
            }

            if (pipeInfo.PipeType != WdfUsbPipeTypeIsochronous) {
                continue;
            }

            if (ExpectedAltCap != NULL) {
                if (pipeInfo.EndpointAddress == ExpectedAltCap->OutEpAddress) {
                    DevCtx->OutIsochPipe = pipe;
                    WdfUsbTargetPipeSetNoMaximumPacketSizeCheck(pipe);
                } else if (pipeInfo.EndpointAddress == ExpectedAltCap->FbEpAddress) {
                    DevCtx->FbIsochPipe = pipe;
                    WdfUsbTargetPipeSetNoMaximumPacketSizeCheck(pipe);
                }
            } else {
                if (WdfUsbTargetPipeIsOutEndpoint(pipe)) {
                    DevCtx->OutIsochPipe = pipe;
                    WdfUsbTargetPipeSetNoMaximumPacketSizeCheck(pipe);
                } else if (WdfUsbTargetPipeIsInEndpoint(pipe)) {
                    DevCtx->FbIsochPipe = pipe;
                    WdfUsbTargetPipeSetNoMaximumPacketSizeCheck(pipe);
                }
            }
        }
    }

    if (DevCtx->OutIsochPipe == NULL || DevCtx->FbIsochPipe == NULL) {
        NUDDC_LOG_ERR("Alt %u missing required Isoch pipes (OUT=%p, FB=%p)",
            AltSetting, DevCtx->OutIsochPipe, DevCtx->FbIsochPipe);
        /* Return to Alt 0 safely */
        WDF_USB_INTERFACE_SELECT_SETTING_PARAMS_INIT_SETTING(&selectParams, 0U);
        NuddcCtrlNoteEp0TransferIfRunning(DevCtx);
        (void)WdfUsbInterfaceSelectSetting(
            DevCtx->AsOutInterface,
            WDF_NO_OBJECT_ATTRIBUTES,
            &selectParams
        );
        NuddcCtrlClearActivePipes(DevCtx);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Cache WDM pipe handles and I/O targets once per Alt selection for DPC hot path */
    DevCtx->OutPipeHandle = WdfUsbTargetPipeWdmGetPipeHandle(DevCtx->OutIsochPipe);
    DevCtx->OutIoTarget   = WdfUsbTargetPipeGetIoTarget(DevCtx->OutIsochPipe);
    DevCtx->FbPipeHandle  = WdfUsbTargetPipeWdmGetPipeHandle(DevCtx->FbIsochPipe);
    DevCtx->FbIoTarget    = WdfUsbTargetPipeGetIoTarget(DevCtx->FbIsochPipe);

    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcCtrlVerifyClockValid(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t RateHz,
    _Out_ PBOOLEAN IsValid
)
{
    uint8_t  valid = 0U;
    ULONG    xfer  = 0;
    NTSTATUS status;

    PAGED_CODE();

    *IsValid = FALSE;

    /*
     * Skip duplicate EP0 CS_CLOCK_VALID transfer when called again for the
     * exact same RateHz within < 500 ms (RateHz == 0 forces an uncached EP0 probe).
     */
    if (RateHz != 0U &&
        DevCtx->LastClockVerifiedRateHz == RateHz &&
        DevCtx->LastClockVerifiedQpc != 0ULL &&
        ReadAcquire(&DevCtx->HardwarePresent) != 0 &&
        ReadAcquire(&DevCtx->DeviceInD0) != 0) {
        LARGE_INTEGER nowQpc      = KeQueryPerformanceCounter(NULL);
        uint64_t      nowTicks    = (nowQpc.QuadPart > 0) ? (uint64_t)nowQpc.QuadPart : 0ULL;
        uint64_t      qpcFreq     = (DevCtx->Hot != NULL && DevCtx->Hot->Engine.QpcFreqHz > 0ULL)
                                  ? DevCtx->Hot->Engine.QpcFreqHz
                                  : 10000000ULL;
        uint64_t      maxAgeTicks = qpcFreq / 2ULL; /* 500 ms */

        if (nowTicks >= DevCtx->LastClockVerifiedQpc &&
            (nowTicks - DevCtx->LastClockVerifiedQpc) < maxAgeTicks) {
            *IsValid = TRUE;
            return STATUS_SUCCESS;
        }
    }

    status = NuddcCtrlSendClassIf(
        DevCtx,
        BmRequestDeviceToHost,
        NUDDC_UAC2_REQ_CUR,
        (uint16_t)(NUDDC_UAC2_CS_CLOCK_VALID_CTRL << 8),
        DevCtx->DescInfo.ClockSourceId,
        &valid,
        (ULONG)sizeof(valid),
        &xfer
    );

    if (NT_SUCCESS(status) && xfer == 1U && valid != 0U) {
        *IsValid = TRUE;
        if (RateHz != 0U) {
            LARGE_INTEGER nowQpc = KeQueryPerformanceCounter(NULL);
            DevCtx->LastClockVerifiedQpc    = (nowQpc.QuadPart > 0) ? (uint64_t)nowQpc.QuadPart : 0ULL;
            DevCtx->LastClockVerifiedRateHz = RateHz;
        }
    } else if (RateHz != 0U) {
        DevCtx->LastClockVerifiedQpc    = 0ULL;
        DevCtx->LastClockVerifiedRateHz = 0U;
    }
    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcCtrlSetSampleRateAndSelectAlt(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t SampleRateHz,
    _In_ const NUDDC_ALT_CAP* TargetAltCap,
    _In_ BOOLEAN SelectActiveAlt
)
{
    NTSTATUS      status;
    uint32_t      rateLe = SampleRateHz;
    uint32_t      attempt;
    uint32_t      elapsedMs = 0U;
    uint32_t      stepMs = 2U;
    BOOLEAN       locked = FALSE;

    PAGED_CODE();

    if (ReadAcquire(&DevCtx->HardwarePresent) == 0 || ReadAcquire(&DevCtx->DeviceInD0) == 0) {
        return STATUS_DEVICE_REMOVED;
    }

    /* 1. Switch IF 1 to Zero-Bandwidth Alt 0 before changing clock (skip redundant Alt 0 -> 0) */
    if (DevCtx->CurrentAsAltSetting != 0U) {
        status = NuddcCtrlSelectAsAltSetting(DevCtx, 0U, NULL);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }

    /* 2. Invalidate cached rate & verify timestamp before SET_CUR */
    DevCtx->HardwareClockRateHz     = 0U;
    DevCtx->LastClockVerifiedQpc    = 0ULL;
    DevCtx->LastClockVerifiedRateHz = 0U;

    /* Program Clock Source 41 (wIndex=0x2900, wValue=0x0100, 4B LE) */
    status = NuddcCtrlSendClassIf(
        DevCtx,
        BmRequestHostToDevice,
        NUDDC_UAC2_REQ_CUR,
        (uint16_t)(NUDDC_UAC2_CS_SAM_FREQ_CTRL << 8),
        DevCtx->DescInfo.ClockSourceId,
        &rateLe,
        (ULONG)sizeof(rateLe),
        NULL
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("SET_CUR sample rate %u Hz on Clock Source %u failed: 0x%08X",
            SampleRateHz, DevCtx->DescInfo.ClockSourceId, status);
        return status;
    }

    /*
     * 3. Poll CS_CLOCK_VALID_CONTROL and read back CS_SAM_FREQ_CONTROL (<= 200 ms budget).
     *    Interruptible wait on DevCtx->HwAbortEvent with 2->4->8->16 ms exponential
     *    backoff so surprise unplug or D0Exit aborts instantly without 10 ms sleep stall.
     */
    for (attempt = 0U; attempt < NUDDC_CLOCK_LOCK_MAX_POLLS; ++attempt) {
        BOOLEAN  valid = FALSE;
        uint32_t readBackRate = 0U;
        ULONG    xfer = 0;

        if (ReadAcquire(&DevCtx->HardwarePresent) == 0 || ReadAcquire(&DevCtx->DeviceInD0) == 0) {
            return STATUS_DEVICE_REMOVED;
        }

        status = NuddcCtrlVerifyClockValid(DevCtx, 0U, &valid);
        if (NT_SUCCESS(status) && valid) {
            status = NuddcCtrlSendClassIf(
                DevCtx,
                BmRequestDeviceToHost,
                NUDDC_UAC2_REQ_CUR,
                (uint16_t)(NUDDC_UAC2_CS_SAM_FREQ_CTRL << 8),
                DevCtx->DescInfo.ClockSourceId,
                &readBackRate,
                (ULONG)sizeof(readBackRate),
                &xfer
            );
            if (NT_SUCCESS(status) && xfer == sizeof(readBackRate) && readBackRate == SampleRateHz) {
                locked = TRUE;
                break;
            }
        }

        /*
         * R5-K3: Fast disconnect abort on CS_CLOCK_VALID / CS_SAM_FREQ readback
         * so surprise unplug aborts immediately without stalling up to 200 ms.
         */
        {
            NTSTATUS abortStatus = (NTSTATUS)NuddcResolveClockLockPollAbortStatus(
                (int32_t)status,
                (ReadAcquire(&DevCtx->HardwarePresent) != 0) ? 1U : 0U,
                (ReadAcquire(&DevCtx->DeviceInD0) != 0) ? 1U : 0U);
            if (!NT_SUCCESS(abortStatus)) {
                NUDDC_LOG_WARN("Clock lock poll aborted on disconnect (0x%08X)", abortStatus);
                return abortStatus;
            }
        }

        if (elapsedMs >= 200U || (attempt + 1U) >= NUDDC_CLOCK_LOCK_MAX_POLLS) {
            break;
        }

        {
            uint32_t waitMs = stepMs;

            if (elapsedMs + waitMs > 200U) {
                waitMs = 200U - elapsedMs;
            }
            if (NuddcWaitHwAbortableMs(DevCtx, waitMs)) {
                NUDDC_LOG_WARN("Clock lock wait aborted immediately by D0Exit/unplug");
                return STATUS_DEVICE_REMOVED;
            }
            elapsedMs += waitMs;
            if (stepMs < 16U) {
                stepMs <<= 1;
            }
        }
    }

    if (!locked) {
        /* NU-DDC stops USB clock when another input (e.g. Optical/Coax) is selected */
        NUDDC_LOG_ERR("Clock Source %u failed to lock at %u Hz within 200 ms",
            DevCtx->DescInfo.ClockSourceId, SampleRateHz);
        return STATUS_DEVICE_NOT_READY;
    }

    /* 4. Optionally select IF 1 active Alt setting (FALSE from SET_FORMAT avoids Alt 0->1->0 churn) */
    if (SelectActiveAlt) {
        status = NuddcCtrlSelectAsAltSetting(DevCtx, TargetAltCap->AltSetting, TargetAltCap);
        if (!NT_SUCCESS(status)) {
            return status;
        }

        NUDDC_LOG_INFO("Clock locked at %u Hz; IF %u Alt %u active (OUT=0x%02X, FB=0x%02X)",
            SampleRateHz,
            TargetAltCap->InterfaceNumber,
            TargetAltCap->AltSetting,
            TargetAltCap->OutEpAddress,
            TargetAltCap->FbEpAddress);
    } else {
        NUDDC_LOG_INFO("Clock locked at %u Hz; IF %u kept at Zero-BW Alt 0 until START",
            SampleRateHz,
            TargetAltCap->InterfaceNumber);
    }

    {
        LARGE_INTEGER nowQpc = KeQueryPerformanceCounter(NULL);
        DevCtx->LastClockVerifiedQpc    = (nowQpc.QuadPart > 0) ? (uint64_t)nowQpc.QuadPart : 0ULL;
        DevCtx->LastClockVerifiedRateHz = SampleRateHz;
    }

    return STATUS_SUCCESS;
}

/*
 * Shared clock verification/reprogramming & IF 1 Alt selection helper (PASSIVE_LEVEL).
 * - Reprograms Clock Source 41 on resume, rate change, or unlocked clock.
 * - SelectActiveAlt==TRUE (StreamStart): ensures IF 1 active Alt & pipes are selected.
 * - SelectActiveAlt==FALSE (SET_FORMAT): ensures IF 1 rests in Zero-BW Alt 0 while idle.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcCtrlEnsureClockAndAlt(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t SampleRateHz,
    _In_ const NUDDC_ALT_CAP* TargetAltCap,
    _In_ BOOLEAN SelectActiveAlt
)
{
    NTSTATUS status;
    BOOLEAN  needProgram;

    PAGED_CODE();

    needProgram = (DevCtx->NeedsClockReprogramAfterResume ||
                   DevCtx->HardwareClockRateHz != SampleRateHz) ? TRUE : FALSE;

    if (!needProgram) {
        BOOLEAN clockValid = FALSE;
        status = NuddcCtrlVerifyClockValid(DevCtx, SampleRateHz, &clockValid);
        if (!NT_SUCCESS(status) || !clockValid) {
            needProgram = TRUE;
        }
    }

    if (needProgram) {
        status = NuddcCtrlSetSampleRateAndSelectAlt(DevCtx, SampleRateHz, TargetAltCap, SelectActiveAlt);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        DevCtx->HardwareClockRateHz            = SampleRateHz;
        DevCtx->NeedsClockReprogramAfterResume = FALSE;
        DevCtx->RateChangedSinceLastPlay       = 1U;
    } else if (SelectActiveAlt) {
        if (DevCtx->CurrentAsAltSetting != TargetAltCap->AltSetting ||
            DevCtx->OutIsochPipe == NULL ||
            DevCtx->FbIsochPipe == NULL) {
            status = NuddcCtrlSelectAsAltSetting(DevCtx, TargetAltCap->AltSetting, TargetAltCap);
            if (!NT_SUCCESS(status)) {
                return status;
            }
        }
    }

    if (!SelectActiveAlt && DevCtx->AsOutInterface != NULL && DevCtx->CurrentAsAltSetting != 0U) {
        (void)NuddcCtrlSelectAsAltSetting(DevCtx, 0U, NULL);
    }

    return STATUS_SUCCESS;
}
