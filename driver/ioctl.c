/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * ioctl.c - IOCTL dispatcher for all 9 METHOD_BUFFERED control codes.
 *
 * - IOCTL_NUDDC_OPEN_STREAM runs in EvtIoInCallerContext (guaranteed caller EPROCESS).
 * - SET_FORMAT skips redundant same-rate Clock 41 SET_CUR (fast CS_CLOCK_VALID check
 *   only) and keeps IF 1 in Zero-BW Alt 0 while idle until START.
 * - SET_FORMAT / START / STOP enforce strict StreamOwnerFile ownership.
 * - GET_CAPS / SET_TUNING_LIVE / GET_STATS allow concurrent nuddc-ctl.exe access.
 */
#include "precomp.h"
#include "trace.h"
#include "driver.h"
#include "shm_ring.h"
#include "ks_bus.h"
#include "uac2_ctrl.h"
#include "stream_engine.h"

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS NuddcHandleGetCaps(_In_ PNUDDC_DEVICE_CONTEXT DevCtx, _In_ WDFREQUEST Request, _Out_ size_t* BytesWritten);
_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS NuddcHandleSetFormat(_In_ PNUDDC_DEVICE_CONTEXT DevCtx, _In_ WDFFILEOBJECT FileObject, _In_ WDFREQUEST Request);
_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS NuddcHandleStart(_In_ PNUDDC_DEVICE_CONTEXT DevCtx, _In_ WDFFILEOBJECT FileObject);
_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS NuddcHandleStop(_In_ PNUDDC_DEVICE_CONTEXT DevCtx, _In_ WDFFILEOBJECT FileObject);
_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS NuddcHandleSetTuningLive(_In_ PNUDDC_DEVICE_CONTEXT DevCtx, _In_ WDFREQUEST Request, _Out_ size_t* BytesWritten);
_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS NuddcHandleGetStats(_In_ PNUDDC_DEVICE_CONTEXT DevCtx, _In_ WDFREQUEST Request, _In_ size_t InputBufferLength, _Out_ size_t* BytesWritten);
_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS NuddcHandleSetTelemetryLease(_In_ PNUDDC_DEVICE_CONTEXT DevCtx, _In_ WDFFILEOBJECT FileObject, _In_ WDFREQUEST Request);
_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS NuddcHandleGetAsioInfo(_In_ PNUDDC_DEVICE_CONTEXT DevCtx, _In_ WDFREQUEST Request, _Out_ size_t* BytesWritten);

/*
 * Note: NuddcEvtIoInCallerContext stays strictly NonPaged (.text) because KMDF may
 * invoke EvtIoInCallerContext at <= DISPATCH_LEVEL. The default I/O queue specifies
 * WdfExecutionLevelPassive, so NuddcEvtIoDeviceControl and all handlers below run
 * strictly at PASSIVE_LEVEL; SpinLock updates live in non-paged helper below.
 */
_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcIoctlApplyEngineFormat(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t SampleRateHz,
    _In_ uint32_t FormatTag,
    _In_ uint32_t BufferFrames,
    _In_ uint32_t SilenceWord,
    _In_ const NUDDC_ALT_CAP* AltCap,
    _In_ BOOLEAN RequestCompactRing,
    _In_ uint32_t ExplicitRingCapFrames,
    _Out_opt_ uint32_t* OutRingCapFrames
);

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, NuddcIoctlApplyEngineFormat)
#pragma alloc_text(PAGE, NuddcHandleGetCaps)
#pragma alloc_text(PAGE, NuddcHandleSetFormat)
#pragma alloc_text(PAGE, NuddcHandleStart)
#pragma alloc_text(PAGE, NuddcHandleStop)
#pragma alloc_text(PAGE, NuddcHandleSetTuningLive)
#pragma alloc_text(PAGE, NuddcHandleGetStats)
#pragma alloc_text(PAGE, NuddcHandleSetTelemetryLease)
#pragma alloc_text(PAGE, NuddcHandleGetAsioInfo)
#pragma alloc_text(PAGE, NuddcEvtIoDeviceControl)
#endif

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcIoctlApplyEngineFormat(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t SampleRateHz,
    _In_ uint32_t FormatTag,
    _In_ uint32_t BufferFrames,
    _In_ uint32_t SilenceWord,
    _In_ const NUDDC_ALT_CAP* AltCap,
    _In_ BOOLEAN RequestCompactRing,
    _In_ uint32_t ExplicitRingCapFrames,
    _Out_opt_ uint32_t* OutRingCapFrames
)
{
    uint32_t ringCap  = NUDDC_RING_CAPACITY_FRAMES;
    int8_t   rateSlot = (int8_t)NuddcPacingSampleRateToSlot(SampleRateHz);
    uint32_t attempt;

    PAGED_CODE();

    if (OutRingCapFrames != NULL) {
        *OutRingCapFrames = NUDDC_RING_CAPACITY_FRAMES;
    }

    for (attempt = 0U; attempt < 16U; ++attempt) {
        NUDDC_LIVE_TUNING_SNAPSHOT snap;
        NUDDC_TUNING_PARAMS        tuning;
        uint16_t                   reqPreroll;
        uint32_t                   expectedGen;

        NuddcStreamLiveTuningSnapshotLocked(DevCtx, &snap);
        tuning      = snap.ActiveTuning;
        reqPreroll  = snap.RequestedPrerollMs;
        expectedGen = tuning.TuningGeneration;

        if (tuning.TuningGeneration <= 1U) {
            NuddcKernelTuningInitDefaults(&tuning, SampleRateHz);
            reqPreroll = tuning.RateChangePrerollMs;
        } else {
            tuning.RateChangePrerollMs = reqPreroll;
            NuddcKernelTuningApplyClamp(&tuning, SampleRateHz);
        }

        if (RequestCompactRing &&
            DevCtx->ChainedMdlsSupported &&
            ((tuning.ExtFlags & NUDDC_EXT_REQ_CHAINED_MDL) != 0U) &&
            ((tuning.ExtFlags & NUDDC_EXT_STAT_CHAINED_MDL_FALLBACK) == 0U) &&
            (snap.ChainedMdlFallbackLatched == 0U) &&
            (tuning.ZeroCopyMode != 0U)) {
            uint32_t batchMult = NUDDC_ASIO_BATCH_CODE_TO_MULT(NUDDC_EXT_GET_BATCH_CODE(tuning.ExtFlags));
            ringCap = NuddcCalcCompactAsioRingCap(SampleRateHz, BufferFrames, batchMult);
        } else {
            ringCap = ExplicitRingCapFrames;
            if (ringCap < 4096U ||
                ringCap > NUDDC_RING_CAPACITY_FRAMES ||
                (ringCap & (ringCap - 1U)) != 0U) {
                ringCap = NUDDC_RING_CAPACITY_FRAMES;
            }
        }

        if (NuddcStreamCommitFormatLocked(
                DevCtx,
                TRUE,
                expectedGen,
                SampleRateHz,
                rateSlot,
                FormatTag,
                BufferFrames,
                SilenceWord,
                AltCap,
                &tuning,
                reqPreroll,
                ringCap)) {
            if (OutRingCapFrames != NULL) {
                *OutRingCapFrames = ringCap;
            }
            return STATUS_SUCCESS;
        }
        YieldProcessor();
    }

    NUDDC_LOG_WARN("NuddcIoctlApplyEngineFormat CAS exhausted after 16 retries");
    return STATUS_RETRY;
}

_Use_decl_annotations_
VOID
NuddcEvtIoInCallerContext(
    WDFDEVICE  Device,
    WDFREQUEST Request
)
{
    WDF_REQUEST_PARAMETERS params;
    NTSTATUS               status;

    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);

    if (params.Type == WdfRequestTypeDeviceControl &&
        params.Parameters.DeviceIoControl.IoControlCode == IOCTL_NUDDC_OPEN_STREAM) {
        if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
            WdfRequestGetRequestorMode(Request) != UserMode) {
            WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
            return;
        }

        /* Strictly PASSIVE_LEVEL verified above; delegate buffer retrieval & mapping to PAGE */
        NuddcShmOpenStreamInCallerContext(Device, Request);
        return;
    }

    /* Forward all other requests to the standard parallel I/O queue */
    status = WdfDeviceEnqueueRequest(Device, Request);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcHandleGetCaps(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDFREQUEST Request,
    _Out_ size_t* BytesWritten
)
{
    NUDDC_CAPS_OUT* outBuf = NULL;
    size_t          outLen = 0;
    NTSTATUS        status;

    PAGED_CODE();
    *BytesWritten = 0;

    status = WdfRequestRetrieveOutputBuffer(
        Request,
        sizeof(NUDDC_CAPS_OUT),
        (PVOID*)&outBuf,
        &outLen
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    NuddcAcquireControlLock(DevCtx);
    NuddcKsRefreshCapsFeatureFlags(DevCtx, &DevCtx->Caps);
    if (DevCtx->ChainedMdlsSupported) {
        DevCtx->Caps.FeaturesFlags |= NUDDC_FEAT_CHAINED_MDLS_SUPPORTED;
    } else {
        DevCtx->Caps.FeaturesFlags &= ~NUDDC_FEAT_CHAINED_MDLS_SUPPORTED;
    }
    RtlCopyMemory(outBuf, &DevCtx->Caps, sizeof(NUDDC_CAPS_OUT));
    NuddcReleaseControlLock(DevCtx);

    *BytesWritten = sizeof(NUDDC_CAPS_OUT);
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcHandleSetFormat(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDFFILEOBJECT FileObject,
    _In_ WDFREQUEST Request
)
{
    PNUDDC_STREAM_ENGINE eng   = &DevCtx->Hot->Engine;
    NUDDC_SET_FORMAT_IN* inBuf = NULL;
    NUDDC_SET_FORMAT_IN  reqIn;
    size_t               inLen = 0;
    NTSTATUS             status;
    NUDDC_ALT_CAP        targetAlt;
    uint32_t             silenceWord;
    uint32_t             ringCap = NUDDC_RING_CAPACITY_FRAMES;
    LONG                 curState;

    PAGED_CODE();

    status = WdfRequestRetrieveInputBuffer(
        Request,
        sizeof(NUDDC_SET_FORMAT_IN),
        (PVOID*)&inBuf,
        &inLen
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlCopyMemory(&reqIn, inBuf, sizeof(reqIn));

    /* Validate v1 PCM 44.1..384 kHz format parameters strictly before taking lock */
    if ((NuddcKernelSampleRateToBit(reqIn.SampleRateHz) & NUDDC_RATE_MASK_V1_ALL) == 0U) {
        return STATUS_NOT_SUPPORTED;
    }
    if (reqIn.FormatTag != NUDDC_FMT_PCM_S32LE) {
        /* v1 supports PCM_S32LE only; Alt 2 RAW_DATA DSD is reserved for v2 */
        return STATUS_NOT_SUPPORTED;
    }
    if (reqIn.AsioBufferFrames < NUDDC_ASIO_MIN_BUFFER_FRAMES ||
        reqIn.AsioBufferFrames > NUDDC_ASIO_MAX_BUFFER_FRAMES) {
        return STATUS_INVALID_PARAMETER;
    }

    NuddcAcquireControlLock(DevCtx);

    if (DevCtx->Shm.StreamOwnerFile != FileObject) {
        status = STATUS_ACCESS_DENIED;
        goto Exit;
    }
    if (ReadAcquire(&DevCtx->HardwarePresent) == 0 || ReadAcquire(&DevCtx->DeviceInD0) == 0) {
        status = STATUS_DEVICE_REMOVED;
        goto Exit;
    }
    if ((DevCtx->Caps.SupportedRatesMask & NuddcKernelSampleRateToBit(reqIn.SampleRateHz)) == 0U) {
        status = STATUS_NOT_SUPPORTED;
        goto Exit;
    }

    if (ReadAcquire(&DevCtx->ActiveStreamOwner) == NUDDC_OWNER_WASAPI) {
        status = STATUS_DEVICE_BUSY;
        goto Exit;
    }

    curState = ReadAcquire(&DevCtx->StreamState);
    if (curState == NUDDC_STATE_RUNNING || curState == NUDDC_STATE_STOPPING) {
        status = STATUS_DEVICE_BUSY;
        goto Exit;
    }

    /*
     * If stream auto-stopped into ERROR (or still holds running bias),
     * purge & drain completely BEFORE changing Alt setting or format.
     * Retained idle pools from a clean STOP survive until NuddcStreamAllocPools
     * reuses or reallocates them on next START.
     */
    if (curState == NUDDC_STATE_ERROR ||
        eng->RunningBiasActive != 0U) {
        NuddcStreamStopAndDrain(DevCtx, TRUE, FALSE, FALSE, FALSE);
    }

    if (DevCtx->DescInfo.PcmAltIndex < 0 ||
        (uint32_t)DevCtx->DescInfo.PcmAltIndex >= DevCtx->DescInfo.AltCapCount) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

    targetAlt   = DevCtx->DescInfo.AltCaps[DevCtx->DescInfo.PcmAltIndex];
    silenceWord = NUDDC_SILENCE_WORD_PCM;

    /*
     * Clock & idle-bandwidth policy:
     *   - Only reprogram Clock Source 41 when rate actually changed or after resume.
     *   - When rate already matches, run a fast non-intrusive CS_CLOCK_VALID check
     *     (reprogramming only if the hardware clock unlocked, e.g. input switched).
     *   - Always return IF 1 to Zero-BW Alt 0 while idle so stopped state holds zero
     *     periodic xHCI bandwidth until NuddcStreamStart selects Alt 1.
     */
    if (DevCtx->NeedsClockReprogramAfterResume ||
        DevCtx->HardwareClockRateHz != reqIn.SampleRateHz) {
        status = NuddcCtrlSetSampleRateAndSelectAlt(DevCtx, reqIn.SampleRateHz, &targetAlt, FALSE);
        if (!NT_SUCCESS(status)) {
            goto Exit;
        }
        DevCtx->HardwareClockRateHz            = reqIn.SampleRateHz;
        DevCtx->NeedsClockReprogramAfterResume = FALSE;
        DevCtx->RateChangedSinceLastPlay       = 1U;
    } else {
        BOOLEAN clockValid = FALSE;
        status = NuddcCtrlVerifyClockValid(DevCtx, reqIn.SampleRateHz, &clockValid);
        if (!NT_SUCCESS(status) || !clockValid) {
            status = NuddcCtrlSetSampleRateAndSelectAlt(DevCtx, reqIn.SampleRateHz, &targetAlt, FALSE);
            if (!NT_SUCCESS(status)) {
                goto Exit;
            }
            DevCtx->HardwareClockRateHz            = reqIn.SampleRateHz;
            DevCtx->NeedsClockReprogramAfterResume = FALSE;
            DevCtx->RateChangedSinceLastPlay       = 1U;
        }
    }

    if (DevCtx->AsOutInterface != NULL && DevCtx->CurrentAsAltSetting != 0U) {
        (void)NuddcCtrlSelectAsAltSetting(DevCtx, 0U, NULL);
    }

    /* Update engine format, tuning clamp (PAGE), and dynamic compact ring capacity */
    status = NuddcIoctlApplyEngineFormat(
        DevCtx,
        reqIn.SampleRateHz,
        reqIn.FormatTag,
        reqIn.AsioBufferFrames,
        silenceWord,
        &targetAlt,
        ((reqIn.Flags & NUDDC_SET_FORMAT_FLAG_COMPACT_RING) != 0U) ? TRUE : FALSE,
        NUDDC_RING_CAPACITY_FRAMES,
        &ringCap
    );
    if (!NT_SUCCESS(status)) {
        goto Exit;
    }

    /* Save ASIO format so ASIO can cleanly resume after an intervening WASAPI session */
    DevCtx->Shm.FormatConfigured        = TRUE;
    DevCtx->Shm.ConfiguredRateHz        = reqIn.SampleRateHz;
    DevCtx->Shm.ConfiguredFormatTag     = reqIn.FormatTag;
    DevCtx->Shm.ConfiguredBufferFrames  = reqIn.AsioBufferFrames;
    DevCtx->Shm.ConfiguredSilenceWord   = silenceWord;
    DevCtx->Shm.ConfiguredRingCapFrames = ringCap;
    DevCtx->Shm.ConfiguredAltCap        = targetAlt;

    NuddcShmUpdateFormatMeta(
        DevCtx,
        reqIn.SampleRateHz,
        reqIn.FormatTag,
        reqIn.AsioBufferFrames,
        silenceWord,
        ringCap
    );

    WriteRelease(&DevCtx->StreamState, NUDDC_STATE_READY);
    status = STATUS_SUCCESS;

Exit:
    NuddcReleaseControlLock(DevCtx);
    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcHandleStart(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDFFILEOBJECT FileObject
)
{
    PNUDDC_STREAM_ENGINE eng = &DevCtx->Hot->Engine;
    NTSTATUS             status;
    LONG                 curOwner;

    PAGED_CODE();

    NuddcAcquireControlLock(DevCtx);

    if (DevCtx->Shm.StreamOwnerFile != FileObject) {
        NuddcReleaseControlLock(DevCtx);
        return STATUS_ACCESS_DENIED;
    }

    if (ReadAcquire(&DevCtx->HardwarePresent) == 0 || ReadAcquire(&DevCtx->DeviceInD0) == 0) {
        NuddcReleaseControlLock(DevCtx);
        return STATUS_DEVICE_REMOVED;
    }

    curOwner = ReadAcquire(&DevCtx->ActiveStreamOwner);
    if (curOwner == NUDDC_OWNER_WASAPI) {
        NuddcReleaseControlLock(DevCtx);
        return STATUS_DEVICE_BUSY;
    }
    if (curOwner == NUDDC_OWNER_ASIO &&
        ReadAcquire(&DevCtx->StreamState) == NUDDC_STATE_RUNNING) {
        NuddcReleaseControlLock(DevCtx);
        return STATUS_SUCCESS;
    }
    if (!DevCtx->Shm.FormatConfigured || DevCtx->Shm.ConfiguredRateHz == 0U) {
        NuddcReleaseControlLock(DevCtx);
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (ReadAcquire(&DevCtx->StreamState) == NUDDC_STATE_ERROR ||
        eng->RunningBiasActive != 0U) {
        NuddcStreamStopAndDrain(DevCtx, TRUE, FALSE, FALSE, FALSE);
    }

    /* Restore ASIO format & unclamped ASIO tuning in case WASAPI ran while ASIO was paused */
    status = NuddcIoctlApplyEngineFormat(
        DevCtx,
        DevCtx->Shm.ConfiguredRateHz,
        DevCtx->Shm.ConfiguredFormatTag,
        DevCtx->Shm.ConfiguredBufferFrames,
        DevCtx->Shm.ConfiguredSilenceWord,
        &DevCtx->Shm.ConfiguredAltCap,
        FALSE,
        DevCtx->Shm.ConfiguredRingCapFrames,
        NULL
    );
    if (!NT_SUCCESS(status)) {
        NuddcReleaseControlLock(DevCtx);
        return status;
    }

    WriteRelease(&DevCtx->ActiveStreamOwner, NUDDC_OWNER_ASIO);
    WriteRelease(&DevCtx->StreamState, NUDDC_STATE_READY);

    status = NuddcStreamStart(DevCtx);
    if (!NT_SUCCESS(status)) {
        NUDDC_SHM_HEADER* hdr = (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa;
        WriteRelease(&DevCtx->ActiveStreamOwner, NUDDC_OWNER_NONE);
        if (hdr != NULL) {
            WriteRelease((volatile LONG*)&hdr->Consumer.StreamState,
                ReadAcquire(&DevCtx->StreamState));
        }
    }

    NuddcReleaseControlLock(DevCtx);
    return status;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcHandleStop(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDFFILEOBJECT FileObject
)
{
    BOOLEAN canTalkToHw;

    PAGED_CODE();

    NuddcAcquireControlLock(DevCtx);

    if (DevCtx->Shm.StreamOwnerFile != FileObject) {
        NuddcReleaseControlLock(DevCtx);
        return STATUS_ACCESS_DENIED;
    }

    /* Only stop the USB engine if ASIO currently owns it (never disturb active WASAPI) */
    if (ReadAcquire(&DevCtx->ActiveStreamOwner) == NUDDC_OWNER_ASIO) {
        canTalkToHw = (ReadAcquire(&DevCtx->HardwarePresent) != 0 &&
                       ReadAcquire(&DevCtx->DeviceInD0) != 0) ? TRUE : FALSE;

        /* Clean user IOCTL_NUDDC_STOP uses graceful 16 ms post-roll & retains pools for same-rate reuse */
        NuddcStreamStopAndDrain(DevCtx, canTalkToHw, FALSE, canTalkToHw, canTalkToHw);
    } else if (ReadAcquire(&DevCtx->StreamState) == NUDDC_STATE_SUSPENDED) {
        /* Explicit STOP while parked in S3 SUSPENDED: clear SUSPENDED so D0Entry skips stale resume wakeup */
        NUDDC_SHM_HEADER* asioHdr = (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa;
        LONG              nextState = DevCtx->Shm.FormatConfigured ? NUDDC_STATE_READY : NUDDC_STATE_OPENED;
        WriteRelease(&DevCtx->StreamState, nextState);
        if (asioHdr != NULL) {
            WriteRelease((volatile LONG*)&asioHdr->Consumer.StreamState, nextState);
        }
    }

    NuddcReleaseControlLock(DevCtx);
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcHandleSetTuningLive(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDFREQUEST Request,
    _Out_ size_t* BytesWritten
)
{
    NUDDC_TUNING_PARAMS* inBuf  = NULL;
    NUDDC_TUNING_PARAMS* outBuf = NULL;
    NUDDC_TUNING_PARAMS  reqCopy;
    size_t               inLen  = 0;
    size_t               outLen = 0;
    NTSTATUS             status;

    PAGED_CODE();
    *BytesWritten = 0;

    status = WdfRequestRetrieveInputBuffer(
        Request,
        sizeof(NUDDC_TUNING_PARAMS),
        (PVOID*)&inBuf,
        &inLen
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfRequestRetrieveOutputBuffer(
        Request,
        sizeof(NUDDC_TUNING_PARAMS),
        (PVOID*)&outBuf,
        &outLen
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* METHOD_BUFFERED shares input/output buffer: copy input before writing output */
    RtlCopyMemory(&reqCopy, inBuf, sizeof(NUDDC_TUNING_PARAMS));

    status = NuddcStreamApplyLiveTuning(DevCtx, &reqCopy, outBuf);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    *BytesWritten = sizeof(NUDDC_TUNING_PARAMS);
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcHandleGetStats(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDFREQUEST Request,
    _In_ size_t InputBufferLength,
    _Out_ size_t* BytesWritten
)
{
    NUDDC_STATS_OUT* outBuf = NULL;
    size_t           outLen = 0;
    uint32_t         flags  = 0U;
    NTSTATUS         status;

    PAGED_CODE();
    *BytesWritten = 0;

    if (InputBufferLength > 0U && InputBufferLength < sizeof(NUDDC_STATS_IN)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (InputBufferLength >= sizeof(NUDDC_STATS_IN)) {
        NUDDC_STATS_IN* inBuf = NULL;
        size_t          inLen = 0;
        status = WdfRequestRetrieveInputBuffer(
            Request,
            sizeof(NUDDC_STATS_IN),
            (PVOID*)&inBuf,
            &inLen
        );
        if (!NT_SUCCESS(status)) {
            return status;
        }
        flags = inBuf->Flags;
    }

    status = WdfRequestRetrieveOutputBuffer(
        Request,
        sizeof(NUDDC_STATS_OUT),
        (PVOID*)&outBuf,
        &outLen
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    NuddcStreamGetStats(
        DevCtx,
        ((flags & NUDDC_STATS_FLAG_RESET) != 0U) ? TRUE : FALSE,
        outBuf
    );
    *BytesWritten = sizeof(NUDDC_STATS_OUT);
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcHandleSetTelemetryLease(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDFFILEOBJECT FileObject,
    _In_ WDFREQUEST Request
)
{
    NUDDC_TELEMETRY_LEASE_IN* inBuf = NULL;
    size_t                    inLen = 0;
    NTSTATUS                  status;

    PAGED_CODE();

    if (FileObject == NULL) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    status = WdfRequestRetrieveInputBuffer(
        Request,
        sizeof(NUDDC_TELEMETRY_LEASE_IN),
        (PVOID*)&inBuf,
        &inLen
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return NuddcStreamSetTelemetryLease(
        DevCtx,
        FileObject,
        (inBuf->Enable != 0U) ? TRUE : FALSE
    );
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS
NuddcHandleGetAsioInfo(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_  WDFREQUEST Request,
    _Out_ size_t* BytesWritten
)
{
    NUDDC_ASIO_INFO_OUT* outBuf = NULL;
    size_t               outLen = 0;
    NTSTATUS             status;

    PAGED_CODE();
    *BytesWritten = 0;

    status = WdfRequestRetrieveOutputBuffer(
        Request,
        sizeof(NUDDC_ASIO_INFO_OUT),
        (PVOID*)&outBuf,
        &outLen
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    NuddcStreamGetAsioInfo(DevCtx, outBuf);
    *BytesWritten = sizeof(NUDDC_ASIO_INFO_OUT);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID
NuddcEvtIoDeviceControl(
    WDFQUEUE   Queue,
    WDFREQUEST Request,
    size_t     OutputBufferLength,
    size_t     InputBufferLength,
    ULONG      IoControlCode
)
{
    WDFDEVICE             device = WdfIoQueueGetDevice(Queue);
    PNUDDC_DEVICE_CONTEXT devCtx = NuddcGetDeviceContext(device);
    WDFFILEOBJECT         fileObject = WdfRequestGetFileObject(Request);
    NTSTATUS              status = STATUS_INVALID_DEVICE_REQUEST;
    size_t                bytesWritten = 0;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    PAGED_CODE();

    switch (IoControlCode) {
    case IOCTL_NUDDC_GET_CAPS:
        status = NuddcHandleGetCaps(devCtx, Request, &bytesWritten);
        break;

    case IOCTL_NUDDC_SET_FORMAT:
        if (fileObject == NULL) {
            status = STATUS_INVALID_DEVICE_REQUEST;
        } else {
            status = NuddcHandleSetFormat(devCtx, fileObject, Request);
        }
        break;

    case IOCTL_NUDDC_START:
        if (fileObject == NULL) {
            status = STATUS_INVALID_DEVICE_REQUEST;
        } else {
            status = NuddcHandleStart(devCtx, fileObject);
        }
        break;

    case IOCTL_NUDDC_STOP:
        if (fileObject == NULL) {
            status = STATUS_INVALID_DEVICE_REQUEST;
        } else {
            status = NuddcHandleStop(devCtx, fileObject);
        }
        break;

    case IOCTL_NUDDC_SET_TUNING_LIVE:
        status = NuddcHandleSetTuningLive(devCtx, Request, &bytesWritten);
        break;

    case IOCTL_NUDDC_GET_STATS:
        status = NuddcHandleGetStats(devCtx, Request, InputBufferLength, &bytesWritten);
        break;

    case IOCTL_NUDDC_SET_TELEMETRY_LEASE:
        status = NuddcHandleSetTelemetryLease(devCtx, fileObject, Request);
        break;

    case IOCTL_NUDDC_GET_ASIO_INFO:
        status = NuddcHandleGetAsioInfo(devCtx, Request, &bytesWritten);
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytesWritten);
}
