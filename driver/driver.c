/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * driver.c - Minimal playback-only KMDF 1.31 driver entry, PnP/Power lifecycle,
 * page-aligned 64B-isolated hot runtime allocation, USB composite initialization
 * (Config 0, IF 0 AC + IF 1 AS OUT, IF 2 DFU untouched), Chained-MDL capability
 * query, per-rate ppm cache invalidation, and safe Surprise Removal / D0 Exit draining.
 */
#include "precomp.h"
#include "trace.h"
#include "driver.h"
#include "uac2_desc.h"
#include "uac2_ctrl.h"
#include "shm_ring.h"
#include "ks_bus.h"
#include "stream_engine.h"
#include "stream_logic.h"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(PAGE, NuddcEvtDeviceAdd)
#pragma alloc_text(PAGE, NuddcEvtDevicePrepareHardware)
#pragma alloc_text(PAGE, NuddcEvtDeviceReleaseHardware)
#pragma alloc_text(PAGE, NuddcEvtDeviceD0Entry)
#pragma alloc_text(PAGE, NuddcEvtDeviceD0Exit)
#pragma alloc_text(PAGE, NuddcEvtDeviceSurpriseRemoval)
#endif

/*
 * Non-paged pure-GPR scalar memory zero/copy helpers:
 *   - volatile UCHAR* head/tail + bulk volatile ULONG_PTR* (8B) loops.
 *   - Immune to MSVC /O1 /O2 /GL memset/memcpy synthesis, 0 XMM, 0 rep.
 *   - Fast for 64 B..48 KB DPC fallback buffers while dropping CRT memcpy/memset
 *     and __cpu_features_init from .text.
 */
_Use_decl_annotations_
__declspec(noinline) void
NuddcZeroMemScalar(
    PVOID  Dst,
    SIZE_T Bytes
)
{
    volatile UCHAR* d   = (volatile UCHAR*)Dst;
    SIZE_T          rem = Bytes;

    while (rem > 0U && (((ULONG_PTR)d) & (sizeof(ULONG_PTR) - 1U)) != 0U) {
        *d++ = 0U;
        rem--;
    }
    if (rem >= sizeof(ULONG_PTR)) {
        volatile ULONG_PTR* d64    = (volatile ULONG_PTR*)d;
        SIZE_T              qwords = rem / sizeof(ULONG_PTR);
        while (qwords > 0U) {
            *d64++ = 0U;
            qwords--;
        }
        d    = (volatile UCHAR*)d64;
        rem &= (sizeof(ULONG_PTR) - 1U);
    }
    while (rem > 0U) {
        *d++ = 0U;
        rem--;
    }
}

_Use_decl_annotations_
__declspec(noinline) void
NuddcCopyMemScalar(
    PVOID       Dst,
    const VOID* Src,
    SIZE_T      Bytes
)
{
    volatile UCHAR*       d   = (volatile UCHAR*)Dst;
    const volatile UCHAR* s   = (const volatile UCHAR*)Src;
    SIZE_T                rem = Bytes;

    while (rem > 0U && (((ULONG_PTR)d) & (sizeof(ULONG_PTR) - 1U)) != 0U) {
        *d++ = *s++;
        rem--;
    }
    if (rem >= sizeof(ULONG_PTR)) {
        volatile ULONG_PTR*       d64    = (volatile ULONG_PTR*)d;
        const volatile ULONG_PTR* s64    = (const volatile ULONG_PTR*)s;
        SIZE_T                    qwords = rem / sizeof(ULONG_PTR);
        while (qwords > 0U) {
            *d64++ = *s64++;
            qwords--;
        }
        d    = (volatile UCHAR*)d64;
        s    = (const volatile UCHAR*)s64;
        rem &= (sizeof(ULONG_PTR) - 1U);
    }
    while (rem > 0U) {
        *d++ = *s++;
        rem--;
    }
}

/* Non-paged helper so PAGE-resident PnP callbacks never acquire SpinLock directly */
_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcInvalidatePpmCacheLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    KIRQL oldIrql;

    if (DevCtx->Hot == NULL) {
        return;
    }

    KeAcquireSpinLock(&DevCtx->Hot->LockLine.SpinLock, &oldIrql);
    NuddcZeroMemScalar(DevCtx->CachedRate16_48, sizeof(DevCtx->CachedRate16_48));
    NuddcZeroMemScalar(DevCtx->CachedFamilyBase16_48, sizeof(DevCtx->CachedFamilyBase16_48));
    NuddcZeroMemScalar(DevCtx->CachedRateValid, sizeof(DevCtx->CachedRateValid));
    NuddcZeroMemScalar(DevCtx->CachedFamilyValid, sizeof(DevCtx->CachedFamilyValid));
    DevCtx->Hot->Engine.PpmCacheHit             = 0U;
    DevCtx->Hot->Engine.FbSparseFallbackLatched = 0U;
    DevCtx->Hot->Engine.FbSparseConsecZeroLen   = 0U;
    KeReleaseSpinLock(&DevCtx->Hot->LockLine.SpinLock, oldIrql);
}

/*
 * Non-paged helper: flush async error-cleanup work item strictly OUTSIDE ControlLock.
 * Placed in non-paged .text (along with NuddcEvtErrorCleanupWorkItem) so PAGE stays <= 9 pages.
 */
_IRQL_requires_(PASSIVE_LEVEL)
static __declspec(noinline) void
NuddcFlushErrorCleanupWorkItem(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    if (DevCtx->ErrorCleanupWorkItem != NULL) {
        WdfWorkItemFlush(DevCtx->ErrorCleanupWorkItem);
    }
}

_Use_decl_annotations_
NTSTATUS
DriverEntry(
    PDRIVER_OBJECT  DriverObject,
    PUNICODE_STRING RegistryPath
)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS          status;

    /* Required when POOL_NX_OPTIN=1 so NonPagedPool defaults to NonPagedPoolNx */
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    WDF_DRIVER_CONFIG_INIT(&config, NuddcEvtDeviceAdd);

    status = WdfDriverCreate(
        DriverObject,
        RegistryPath,
        WDF_NO_OBJECT_ATTRIBUTES,
        &config,
        WDF_NO_HANDLE
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("WdfDriverCreate failed: 0x%08X", status);
    }
    return status;
}

/*
 * EvtDestroyCallback (NonPaged, valid at <= DISPATCH_LEVEL):
 * Runs ONLY after every WdfObjectReference (including child KS InterfaceReference)
 * drops to 0, preventing surprise-removal UAF / NULL dereference on DevCtx->Hot.
 */
_Use_decl_annotations_
VOID
NuddcEvtDeviceContextDestroy(
    WDFOBJECT DeviceObject
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = NuddcGetDeviceContext(DeviceObject);

    if (devCtx->Hot != NULL) {
        ExFreePoolWithTag(devCtx->Hot, NUDDC_POOL_TAG_HOT);
        devCtx->Hot = NULL;
    }
}

static const UNICODE_STRING kDeviceSddl        = RTL_CONSTANT_STRING(NUDDC_DEVICE_SDDL);
static const UNICODE_STRING kPowerReasonString = RTL_CONSTANT_STRING(L"NU-DDC Unofficial Audio Streaming");

_Use_decl_annotations_
NTSTATUS
NuddcEvtDeviceAdd(
    WDFDRIVER       Driver,
    PWDFDEVICE_INIT DeviceInit
)
{
    NTSTATUS                     status;
    WDFDEVICE                    device;
    PNUDDC_DEVICE_CONTEXT        devCtx;
    PNUDDC_HOT_RUNTIME           hot;
    SIZE_T                       hotAllocBytes;
    WDF_OBJECT_ATTRIBUTES        devAttrs;
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    WDF_FILEOBJECT_CONFIG        fileConfig;
    WDF_IO_QUEUE_CONFIG          queueConfig;
    LARGE_INTEGER                qpcFreq;
    uint32_t                     s;

    UNREFERENCED_PARAMETER(Driver);
    PAGED_CODE();

    /*
     * Dual-role handle design:
     * Do NOT call WdfDeviceInitSetExclusive so nuddc-ctl.exe can open a concurrent
     * control/telemetry handle while the ASIO player owns the exclusive stream.
     */
    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_NUDDC);
    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);
    WdfDeviceInitSetDeviceClass(DeviceInit, &GUID_DEVCLASS_NUDDC);
    /* Required before WdfDeviceInitAssignSDDLString on unnamed FDOs (IoCreateDeviceSecure) */
    WdfDeviceInitSetCharacteristics(
        DeviceInit,
        FILE_AUTOGENERATED_DEVICE_NAME | FILE_DEVICE_SECURE_OPEN,
        TRUE
    );

    status = WdfDeviceInitAssignSDDLString(DeviceInit, &kDeviceSddl);
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("WdfDeviceInitAssignSDDLString failed: 0x%08X", status);
        return status;
    }

    NuddcZeroMemScalar(&pnpCallbacks, sizeof(pnpCallbacks));
    pnpCallbacks.Size                     = WDF_STRUCTURE_SIZE(WDF_PNPPOWER_EVENT_CALLBACKS);
    pnpCallbacks.EvtDevicePrepareHardware = NuddcEvtDevicePrepareHardware;
    pnpCallbacks.EvtDeviceReleaseHardware = NuddcEvtDeviceReleaseHardware;
    pnpCallbacks.EvtDeviceD0Entry         = NuddcEvtDeviceD0Entry;
    pnpCallbacks.EvtDeviceD0Exit          = NuddcEvtDeviceD0Exit;
    pnpCallbacks.EvtDeviceSurpriseRemoval = NuddcEvtDeviceSurpriseRemoval;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

    /* EvtFileCleanup guarantees safe SHM unmap & TelemetryLease release even on taskkill /f */
    {
        WDF_OBJECT_ATTRIBUTES fileAttrs;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileAttrs, NUDDC_FILE_CONTEXT);
        WDF_FILEOBJECT_CONFIG_INIT(
            &fileConfig,
            WDF_NO_EVENT_CALLBACK,
            WDF_NO_EVENT_CALLBACK,
            NuddcEvtFileCleanup
        );
        WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileConfig, &fileAttrs);
    }

    /* EvtIoInCallerContext handles IOCTL_NUDDC_OPEN_STREAM in caller process context */
    WdfDeviceInitSetIoInCallerContextCallback(DeviceInit, NuddcEvtIoInCallerContext);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttrs, NUDDC_DEVICE_CONTEXT);
    devAttrs.EvtDestroyCallback = NuddcEvtDeviceContextDestroy;
    status = WdfDeviceCreate(&DeviceInit, &devAttrs, &device);
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("WdfDeviceCreate failed: 0x%08X", status);
        return status;
    }

    devCtx = NuddcGetDeviceContext(device);
    NuddcZeroMemScalar(devCtx, sizeof(*devCtx));
    devCtx->Device = device;

    /*
     * Allocate NUDDC_HOT_RUNTIME as >= PAGE_SIZE (4096B) NonPagedPoolNx so Windows
     * guarantees 4096B (hence 64B) hardware cache-line alignment for all hot sub-blocks.
     * Freed automatically by NuddcEvtDeviceContextDestroy after all WDF refs reach 0.
     */
    hotAllocBytes = (sizeof(NUDDC_HOT_RUNTIME) >= PAGE_SIZE)
                  ? sizeof(NUDDC_HOT_RUNTIME)
                  : PAGE_SIZE;
    hot = (PNUDDC_HOT_RUNTIME)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        hotAllocBytes,
        NUDDC_POOL_TAG_HOT
    );
    if (hot == NULL) {
        NUDDC_LOG_ERR("ExAllocatePool2(NUDDC_HOT_RUNTIME, %Iu) failed", hotAllocBytes);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    NT_ASSERT((((ULONG_PTR)hot) & 63U) == 0U);
    devCtx->Hot = hot;

    /* Inline SynchronizationEvent ControlLock (immune to WDF child-handle disposal) */
    KeInitializeEvent(&devCtx->ControlLock, SynchronizationEvent, TRUE);
    KeInitializeEvent(&devCtx->HwAbortEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&devCtx->PersistLock, SynchronizationEvent, TRUE);

    KeInitializeSpinLock(&hot->LockLine.SpinLock);
    KeInitializeEvent(&hot->Engine.AllUrbsDrainedEvent, NotificationEvent, TRUE);
    for (s = 0U; s < NUDDC_OUT_URB_SLOTS; ++s) {
        hot->ZcLine.ZcStartFrames[s] = ~0ULL;
    }
    (void)KeQueryPerformanceCounter(&qpcFreq);
    hot->Engine.QpcFreqHz = (qpcFreq.QuadPart > 0) ? (uint64_t)qpcFreq.QuadPart : 10000000ULL;
    NuddcKernelTuningInitDefaults(&hot->Engine.ActiveTuning, 44100U);
    hot->Engine.RequestedPrerollMs      = hot->Engine.ActiveTuning.RateChangePrerollMs;
    NuddcStreamLoadPersistedTuning(devCtx);
    hot->Engine.EffectiveTelemFull      = (hot->Engine.ActiveTuning.TelemetryMode == NUDDC_TELEM_FULL) ? 1U : 0U;
    hot->Engine.ActiveRateSlot          = -1;
    hot->Engine.LastOutEndedWithSilence = 1U;
    hot->Engine.ShmUrbMetaDirty         = 1U;
    hot->Engine.ActiveRingCapFrames     = NUDDC_RING_CAPACITY_FRAMES;
    hot->Engine.ActiveRingMask          = NUDDC_RING_MASK;

    /* Pre-allocate 1 PASSIVE_LEVEL work item for async DPC ERROR power cleanup (0 runtime allocs) */
    {
        WDF_WORKITEM_CONFIG   workItemConfig;
        WDF_OBJECT_ATTRIBUTES workItemAttrs;

        WDF_WORKITEM_CONFIG_INIT(&workItemConfig, NuddcEvtErrorCleanupWorkItem);
        workItemConfig.AutomaticSerialization = FALSE;
        WDF_OBJECT_ATTRIBUTES_INIT(&workItemAttrs);
        workItemAttrs.ParentObject = device;

        status = WdfWorkItemCreate(
            &workItemConfig,
            &workItemAttrs,
            &devCtx->ErrorCleanupWorkItem
        );
        if (!NT_SUCCESS(status)) {
            NUDDC_LOG_ERR("WdfWorkItemCreate(ErrorCleanup) failed: 0x%08X", status);
            return status;
        }
    }

    /* Parallel default queue at PASSIVE_LEVEL so GET_STATS / SET_TUNING_LIVE never stall */
    {
        WDF_OBJECT_ATTRIBUTES queueAttrs;
        WDF_OBJECT_ATTRIBUTES_INIT(&queueAttrs);
        queueAttrs.ExecutionLevel = WdfExecutionLevelPassive;

        NuddcZeroMemScalar(&queueConfig, sizeof(queueConfig));
        queueConfig.Size         = WDF_STRUCTURE_SIZE(WDF_IO_QUEUE_CONFIG);
        queueConfig.PowerManaged = WdfUseDefault;
        queueConfig.DefaultQueue = TRUE;
        queueConfig.DispatchType = WdfIoQueueDispatchParallel;
        queueConfig.Settings.Parallel.NumberOfPresentedRequests = (ULONG)-1;
        queueConfig.EvtIoDeviceControl = NuddcEvtIoDeviceControl;

        status = WdfIoQueueCreate(device, &queueConfig, &queueAttrs, WDF_NO_HANDLE);
        if (!NT_SUCCESS(status)) {
            NUDDC_LOG_ERR("WdfIoQueueCreate failed: 0x%08X", status);
            return status;
        }
    }

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_NUDDC, NULL);
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("WdfDeviceCreateDeviceInterface failed: 0x%08X", status);
        return status;
    }

    /* Conditionally enumerate static PortCls WaveRT child PDO (EnableWasapiChild=1) */
    status = NuddcKsBusInitInDeviceAdd(devCtx);
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("NuddcKsBusInitInDeviceAdd failed: 0x%08X", status);
        return status;
    }

    NUDDC_LOG_INFO("Device created successfully (KMDF 1.31, Hot=%p, WasapiChild=%u)",
        hot, (unsigned)devCtx->Ks.WasapiChildEnabled);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
NuddcEvtDevicePrepareHardware(
    WDFDEVICE    Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
)
{
    PNUDDC_DEVICE_CONTEXT               devCtx = NuddcGetDeviceContext(Device);
    WDF_USB_DEVICE_CREATE_CONFIG        usbCreateCfg;
    WDF_USB_DEVICE_SELECT_CONFIG_PARAMS selParams;
    NTSTATUS                            status;
    BYTE                                numIfs;
    BYTE                                idx;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PAGED_CODE();

    NuddcAcquireControlLock(devCtx);

    /* Invalidate per-rate crystal ppm seed cache on fresh hardware enumeration */
    NuddcInvalidatePpmCacheLocked(devCtx);

    /* 1. Create WDFUSBDEVICE with USBD_CLIENT_CONTRACT_VERSION_602 for USB3 Isoch URB support */
    if (devCtx->UsbDevice == NULL) {
        WDF_USB_DEVICE_CREATE_CONFIG_INIT(&usbCreateCfg, USBD_CLIENT_CONTRACT_VERSION_602);
        status = WdfUsbTargetDeviceCreateWithParameters(
            Device,
            &usbCreateCfg,
            WDF_NO_OBJECT_ATTRIBUTES,
            &devCtx->UsbDevice
        );
        if (!NT_SUCCESS(status)) {
            NUDDC_LOG_ERR("WdfUsbTargetDeviceCreateWithParameters failed: 0x%08X", status);
            NuddcReleaseControlLock(devCtx);
            return status;
        }
    }

    /* 2. Retrieve & parse Config Index 0 (231B on real NU-DDC; ignores bNumConfigurations=2 quirk) */
    status = NuddcDescFetchAndParse(devCtx);
    if (!NT_SUCCESS(status)) {
        NuddcReleaseControlLock(devCtx);
        return status;
    }

    /* 2b. Query xHCI Chained-MDL capability (100% Zero-Copy ring wraparound) */
    {
        NTSTATUS capStatus = WdfUsbTargetDeviceQueryUsbCapability(
            devCtx->UsbDevice,
            &GUID_USB_CAPABILITY_CHAINED_MDLS,
            0,
            NULL,
            NULL
        );
        devCtx->ChainedMdlsSupported = NT_SUCCESS(capStatus) ? TRUE : FALSE;
        if (devCtx->ChainedMdlsSupported) {
            devCtx->Caps.FeaturesFlags |= NUDDC_FEAT_CHAINED_MDLS_SUPPORTED;
        } else {
            devCtx->Caps.FeaturesFlags &= ~NUDDC_FEAT_CHAINED_MDLS_SUPPORTED;
        }
        NUDDC_LOG_INFO("USB capability CHAINED_MDLS: supported=%u (0x%08X)",
            (unsigned)devCtx->ChainedMdlsSupported, capStatus);
    }

    /* 3. Select multi-interface Configuration 1 (all interfaces start at Alt 0) */
    WDF_USB_DEVICE_SELECT_CONFIG_PARAMS_INIT_MULTIPLE_INTERFACES(&selParams, 0, NULL);
    status = WdfUsbTargetDeviceSelectConfig(
        devCtx->UsbDevice,
        WDF_NO_OBJECT_ATTRIBUTES,
        &selParams
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("WdfUsbTargetDeviceSelectConfig failed: 0x%08X", status);
        NuddcReleaseControlLock(devCtx);
        return status;
    }

    /* 4. Bind only IF 0 (AC) and IF 1 (AS OUT); IF 2 (DFU) is strictly untouched */
    devCtx->AcInterface         = NULL;
    devCtx->AsOutInterface      = NULL;
    NuddcCtrlClearActivePipes(devCtx);
    devCtx->HardwareClockRateHz = 0U;

    numIfs = WdfUsbTargetDeviceGetNumInterfaces(devCtx->UsbDevice);
    for (idx = 0; idx < numIfs; ++idx) {
        WDFUSBINTERFACE usbIf = WdfUsbTargetDeviceGetInterface(devCtx->UsbDevice, idx);
        BYTE ifNum;
        if (usbIf == NULL) {
            continue;
        }
        ifNum = WdfUsbInterfaceGetInterfaceNumber(usbIf);
        if (ifNum == devCtx->DescInfo.AcInterfaceNumber) {
            devCtx->AcInterface = usbIf;
        } else if (ifNum == devCtx->DescInfo.AsOutInterfaceNumber) {
            devCtx->AsOutInterface = usbIf;
        }
        /* DFU interface (IF 2) intentionally ignored */
    }

    if (devCtx->AcInterface == NULL || devCtx->AsOutInterface == NULL) {
        NUDDC_LOG_ERR("Required USB interfaces not found (AC=%p, AS=%p)",
            devCtx->AcInterface, devCtx->AsOutInterface);
        NuddcReleaseControlLock(devCtx);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* 5. Query USB_BUS_INTERFACE_USBDI_V1 for DISPATCH_LEVEL QueryBusTime (seed/recovery only) */
    if (!devCtx->HasBusInterface) {
        NuddcZeroMemScalar(&devCtx->BusInterface, sizeof(devCtx->BusInterface));
        status = WdfFdoQueryForInterface(
            Device,
            &USB_BUS_INTERFACE_USBDI_GUID,
            (PINTERFACE)&devCtx->BusInterface,
            sizeof(devCtx->BusInterface),
            USB_BUSIF_USBDI_VERSION_1,
            NULL
        );
        if (NT_SUCCESS(status) && devCtx->BusInterface.QueryBusTime != NULL) {
            devCtx->HasBusInterface = TRUE;
        } else {
            if (NT_SUCCESS(status) && devCtx->BusInterface.InterfaceDereference != NULL) {
                devCtx->BusInterface.InterfaceDereference(devCtx->BusInterface.BusContext);
            }
            NuddcZeroMemScalar(&devCtx->BusInterface, sizeof(devCtx->BusInterface));
            devCtx->HasBusInterface = FALSE;
        }
    }

    /* 5b. Create sleep-prevention PowerRequest object (held only between START and STOP) */
    if (devCtx->PowerRequest == NULL) {
        COUNTED_REASON_CONTEXT reasonCtx;
        NTSTATUS               prStatus;

        NuddcZeroMemScalar(&reasonCtx, sizeof(reasonCtx));
        reasonCtx.Version      = DIAGNOSTIC_REASON_VERSION;
        reasonCtx.Flags        = DIAGNOSTIC_REASON_SIMPLE_STRING;
        reasonCtx.SimpleString = kPowerReasonString;

        prStatus = PoCreatePowerRequest(
            &devCtx->PowerRequest,
            WdfDeviceWdmGetDeviceObject(Device),
            &reasonCtx
        );
        if (!NT_SUCCESS(prStatus)) {
            NUDDC_LOG_WARN("PoCreatePowerRequest failed (non-fatal): 0x%08X", prStatus);
            devCtx->PowerRequest = NULL;
        }
        devCtx->SystemPowerRequestActive = FALSE;
    }

    /* 6. Mark hardware present and run UAC2 init guards (Selector 40, Clock 41 RANGE, FU 10) */
    devCtx->HardwareClockRateHz            = 0U;
    devCtx->LastClockVerifiedQpc           = 0ULL;
    devCtx->LastClockVerifiedRateHz        = 0U;
    devCtx->HasEnteredD0Once               = FALSE;
    devCtx->NeedsClockReprogramAfterResume = FALSE;
    devCtx->RateChangedSinceLastPlay       = 0U;
    KeClearEvent(&devCtx->HwAbortEvent);
    WriteRelease(&devCtx->HardwarePresent, 1);

    status = NuddcCtrlInitDevice(devCtx);
    if (!NT_SUCCESS(status)) {
        WriteRelease(&devCtx->HardwarePresent, 0);
        NuddcReleaseControlLock(devCtx);
        return status;
    }

    NuddcReleaseControlLock(devCtx);
    return STATUS_SUCCESS;
}

#define NUDDC_D0_RESUME_INIT_MAX_RETRIES 2U
#define NUDDC_D0_RESUME_RETRY_WAIT_MS    25U

_Use_decl_annotations_
NTSTATUS
NuddcEvtDeviceD0Entry(
    WDFDEVICE              Device,
    WDF_POWER_DEVICE_STATE PreviousState
)
{
    PNUDDC_DEVICE_CONTEXT devCtx         = NuddcGetDeviceContext(Device);
    NTSTATUS              initStatus     = STATUS_SUCCESS;
    BOOLEAN               requestRestart = FALSE;

    PAGED_CODE();

    /*
     * Acquire ControlLock BEFORE publishing DeviceInD0 = 1 so no waiting ASIO or
     * WASAPI thread can start Isoch URBs against reset hardware or race with
     * pipe/clock reset during S3/D3 -> D0 resume.
     */
    NuddcAcquireControlLock(devCtx);
    KeClearEvent(&devCtx->HwAbortEvent);

    {
        BOOLEAN isResume = (devCtx->HasEnteredD0Once && PreviousState != WdfPowerDeviceD3Final)
                         ? TRUE : FALSE;
        BOOLEAN aborted  = FALSE;

        if (isResume) {
            NuddcInvalidatePpmCacheLocked(devCtx);
            if (ReadAcquire(&devCtx->HardwarePresent) != 0) {
                uint32_t attempt;

                NUDDC_LOG_INFO("D0Entry resume from state %d: re-normalizing UAC2 controls",
                    (int)PreviousState);
                /*
                 * R5-K1: Bounded 2x retry (25 ms HwAbortEvent-interruptible wait) on
                 * post-S3/S4 resume port settle lag while HardwarePresent != 0.
                 */
                for (attempt = 0U; attempt <= NUDDC_D0_RESUME_INIT_MAX_RETRIES; ++attempt) {
                    if (ReadAcquire(&devCtx->HardwarePresent) == 0) {
                        initStatus = STATUS_DEVICE_REMOVED;
                        break;
                    }
                    initStatus = NuddcCtrlInitDevice(devCtx);
                    if (NuddcShouldRetryD0ResumeInit(
                            (int32_t)initStatus,
                            (ReadAcquire(&devCtx->HardwarePresent) != 0) ? 1U : 0U,
                            attempt,
                            NUDDC_D0_RESUME_INIT_MAX_RETRIES) == 0) {
                        break;
                    }
                    if (NuddcWaitHwAbortableMs(devCtx, NUDDC_D0_RESUME_RETRY_WAIT_MS)) {
                        initStatus = STATUS_DEVICE_REMOVED;
                        aborted    = TRUE;
                        break;
                    }
                }
                NuddcCtrlClearActivePipes(devCtx);
                devCtx->HardwareClockRateHz            = 0U;
                devCtx->LastClockVerifiedQpc           = 0ULL;
                devCtx->LastClockVerifiedRateHz        = 0U;
                devCtx->NeedsClockReprogramAfterResume = TRUE;
                devCtx->RateChangedSinceLastPlay       = 1U;
            }
        } else {
            devCtx->HasEnteredD0Once = TRUE;
        }

        if (ReadAcquire(&devCtx->HardwarePresent) != 0) {
            WriteRelease(&devCtx->DeviceInD0, 1);
        }

        /*
         * S3 2-stage resume: if D0Exit parked an active ASIO session in SUSPENDED,
         * transition to READY/OPENED/CLOSED (or ERROR if re-init failed) ONLY AFTER
         * DeviceInD0 == 1, then signal NotifyEvent so ASIO issues kAsioResetRequest
         * against live hardware instead of racing with D0Exit.
         */
        if (ReadAcquire(&devCtx->StreamState) == NUDDC_STATE_SUSPENDED) {
            NUDDC_SHM_HEADER* asioHdr = (NUDDC_SHM_HEADER*)devCtx->Shm.ShmKernelVa;
            LONG nextState;

            if (!NT_SUCCESS(initStatus) || ReadAcquire(&devCtx->HardwarePresent) == 0) {
                nextState = NUDDC_STATE_ERROR;
            } else if (devCtx->Shm.StreamOwnerFile != NULL) {
                nextState = devCtx->Shm.FormatConfigured ? NUDDC_STATE_READY : NUDDC_STATE_OPENED;
            } else {
                nextState = NUDDC_STATE_CLOSED;
            }

            WriteRelease(&devCtx->StreamState, nextState);
            if (asioHdr != NULL) {
                WriteRelease((volatile LONG*)&asioHdr->Consumer.StreamState, nextState);
            }
            if (devCtx->Shm.NotifyEvent != NULL) {
                KeSetEvent(devCtx->Shm.NotifyEvent, IO_NO_INCREMENT, FALSE);
            }
        }

        /*
         * Wake blocked WaveRT threads on abnormal S3 resume ONLY when HardwarePresent == 0.
         * When HardwarePresent != 0 and UAC2 re-init failed, leave wakeup to child
         * OnPowerResumeLocked() so m_ResumeFailed = 1 is published before signaling events.
         */
        if (NuddcShouldSignalWaveRtOnD0Resume(
                isResume ? 1 : 0,
                devCtx->Ks.StreamOpen ? 1 : 0,
                (ReadAcquire(&devCtx->HardwarePresent) != 0) ? 1 : 0,
                NT_SUCCESS(initStatus) ? 1 : 0) != 0) {
            NuddcKsSignalAllNotifyEvents(devCtx);
        }

        requestRestart = (NuddcShouldRequestRestartOnD0ResumeFail(
                              isResume ? 1U : 0U,
                              (ReadAcquire(&devCtx->HardwarePresent) != 0) ? 1U : 0U,
                              (int32_t)initStatus,
                              aborted ? 1U : 0U) != 0) ? TRUE : FALSE;
    }

    NuddcReleaseControlLock(devCtx);

    /*
     * R5-K1: Never return initStatus failure from D0Entry (causes KMDF Code 43/10
     * NoRestart and breaks Path B WaveRT wakeup). If all resume retries still failed
     * while hardware remains attached, request asynchronous KMDF restart outside
     * ControlLock and return STATUS_SUCCESS.
     */
    if (requestRestart && ReadAcquire(&devCtx->HardwarePresent) != 0) {
        NUDDC_LOG_ERR("D0Entry resume UAC2 re-init failed after retries (0x%08X); requesting restart",
            initStatus);
        WdfDeviceSetFailed(Device, WdfDeviceFailedAttemptRestart);
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
NuddcEvtDeviceD0Exit(
    WDFDEVICE              Device,
    WDF_POWER_DEVICE_STATE TargetState
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = NuddcGetDeviceContext(Device);
    BOOLEAN               canTalkToHw;
    BOOLEAN               isPowerSuspend = (TargetState != WdfPowerDeviceD3Final) ? TRUE : FALSE;

    PAGED_CODE();

    WriteRelease(&devCtx->DeviceInD0, 0);
    /* Immediately abort any in-flight EP0 clock settle wait before acquiring ControlLock */
    (void)KeSetEvent(&devCtx->HwAbortEvent, IO_NO_INCREMENT, FALSE);

    NuddcAcquireControlLock(devCtx);
    devCtx->LastClockVerifiedQpc    = 0ULL;
    devCtx->LastClockVerifiedRateHz = 0U;
    canTalkToHw = (ReadAcquire(&devCtx->HardwarePresent) != 0) ? TRUE : FALSE;
    if (isPowerSuspend && ReadAcquire(&devCtx->ActiveStreamOwner) == NUDDC_OWNER_ASIO) {
        NuddcStreamSuspendAndDrain(devCtx, canTalkToHw);
    } else {
        NuddcStreamStopAndDrain(devCtx, canTalkToHw, FALSE, FALSE, FALSE);
    }
    NuddcReleaseControlLock(devCtx);

    /* Flush async error-cleanup work item strictly OUTSIDE ControlLock (0 URBs in flight) */
    NuddcFlushErrorCleanupWorkItem(devCtx);

    return STATUS_SUCCESS;
}

/*
 * Non-paged async DPC ERROR cleanup workitem callback (PASSIVE_LEVEL, 0 B PAGE, 0 B Hot-6):
 * KA-2: performs full passive teardown (URB purge/drain, pool release, PowerRequest clear,
 * IF 1 Alt 0 return, ActiveStreamOwner -> NONE, idle tuning restore) if an async DPC faulted
 * the stream into NUDDC_STATE_ERROR and the client stays open/hung.
 * Strictly idempotent under ControlLock (0 Stop+Restart race; lock order ControlLock -> SpinLock,
 * never acquires PersistLock).
 */
_Use_decl_annotations_
VOID
NuddcEvtErrorCleanupWorkItem(
    WDFWORKITEM WorkItem
)
{
    WDFDEVICE             device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PNUDDC_DEVICE_CONTEXT devCtx;

    if (device == NULL) {
        return;
    }
    devCtx = NuddcGetDeviceContext(device);
    if (devCtx == NULL) {
        return;
    }

    NuddcAcquireControlLock(devCtx);
    if (devCtx->Hot != NULL) {
        BOOLEAN hwPresent   = (ReadAcquire(&devCtx->HardwarePresent) != 0) ? TRUE : FALSE;
        BOOLEAN devInD0     = (ReadAcquire(&devCtx->DeviceInD0) != 0) ? TRUE : FALSE;
        BOOLEAN canTalkToHw = (hwPresent && devInD0) ? TRUE : FALSE;

        if (NuddcShouldRunErrorCleanupTeardown(
                (int32_t)ReadAcquire(&devCtx->StreamState),
                (int32_t)ReadAcquire(&devCtx->ActiveStreamOwner),
                devCtx->Hot->Engine.RunningBiasActive,
                devCtx->SystemPowerRequestActive ? 1U : 0U,
                hwPresent ? 1U : 0U,
                devInD0 ? 1U : 0U,
                devCtx->CurrentAsAltSetting) != 0) {
            NuddcStreamStopAndDrain(devCtx, canTalkToHw, TRUE, FALSE, FALSE);
            NUDDC_LOG_INFO("Async ERROR workitem completed full passive teardown (canTalkToHw=%u)",
                (unsigned)canTalkToHw);
        }
    }
    NuddcReleaseControlLock(devCtx);
}

/*
 * KA-2 Residual ERROR clear helper (non-paged .text, 0 B PAGE, 0 B Hot-6):
 * Caller MUST hold DevCtx->ControlLock (may also hold Hot->LockLine.SpinLock at
 * DISPATCH_LEVEL as in NuddcKsCloseStreamLocked).
 *   - IncludeAsioShm == FALSE (WASAPI STOP / pin CLOSE): clears residual DevCtx->StreamState
 *     ONLY (never touches asioHdr).
 *   - IncludeAsioShm == TRUE  (ASIO IOCTL_NUDDC_STOP): clears residual ERROR when either
 *     DevCtx->StreamState == ERROR or asioHdr->Consumer.StreamState == ERROR, synchronizing
 *     both to READY/OPENED so cross-owner WASAPI STOP/CLOSE can never strand asioHdr at ERROR.
 */
_Use_decl_annotations_
__declspec(noinline) VOID
NuddcClearResidualErrorIfIdle(
    PNUDDC_DEVICE_CONTEXT DevCtx,
    BOOLEAN IncludeAsioShm
)
{
    LONG              devState  = ReadAcquire(&DevCtx->StreamState);
    LONG              curOwner  = ReadAcquire(&DevCtx->ActiveStreamOwner);
    uint8_t           hwPresent = (ReadAcquire(&DevCtx->HardwarePresent) != 0) ? 1U : 0U;
    uint8_t           devInD0   = (ReadAcquire(&DevCtx->DeviceInD0) != 0) ? 1U : 0U;
    NUDDC_SHM_HEADER* asioHdr   = IncludeAsioShm ? (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa : NULL;
    int               shouldClear;

    if (IncludeAsioShm) {
        LONG shmState = (asioHdr != NULL)
                      ? ReadAcquire((volatile LONG*)&asioHdr->Consumer.StreamState)
                      : (LONG)NUDDC_STATE_CLOSED;
        shouldClear = NuddcShouldClearResidualErrorOnAsioStop(
            (int32_t)devState,
            (int32_t)shmState,
            (int32_t)curOwner,
            hwPresent,
            devInD0);
    } else {
        shouldClear = NuddcShouldClearResidualErrorOnStop(
            (int32_t)devState,
            (int32_t)curOwner,
            hwPresent,
            devInD0);
    }

    if (shouldClear != 0) {
        LONG nextState = (LONG)NuddcResolveResidualClearedStreamState(
            (DevCtx->Shm.StreamOwnerFile != NULL) ? 1U : 0U,
            DevCtx->Shm.FormatConfigured ? 1U : 0U);
        WriteRelease(&DevCtx->StreamState, nextState);
        if (asioHdr != NULL) {
            WriteRelease((volatile LONG*)&asioHdr->Consumer.StreamState, nextState);
        }
    }
}

_Use_decl_annotations_
VOID
NuddcEvtDeviceSurpriseRemoval(
    WDFDEVICE Device
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = NuddcGetDeviceContext(Device);

    PAGED_CODE();

    NUDDC_LOG_WARN("SurpriseRemoval received; cancelling all URBs and draining");

    /* Prevent any further EP0/URB submissions immediately */
    WriteRelease(&devCtx->HardwarePresent, 0);
    WriteRelease(&devCtx->DeviceInD0, 0);
    (void)KeSetEvent(&devCtx->HwAbortEvent, IO_NO_INCREMENT, FALSE);

    NuddcAcquireControlLock(devCtx);
    devCtx->LastClockVerifiedQpc    = 0ULL;
    devCtx->LastClockVerifiedRateHz = 0U;
    /* Device is physically gone: cancel & drain URBs, skip Alt 0 EP0, mark ERROR & wake user */
    NuddcStreamStopAndDrain(devCtx, FALSE, TRUE, FALSE, FALSE);
    /* Invalidate per-rate and family crystal ppm seed caches on unplug */
    NuddcInvalidatePpmCacheLocked(devCtx);
    NuddcReleaseControlLock(devCtx);

    /* Flush async error-cleanup work item strictly OUTSIDE ControlLock (0 URBs in flight) */
    NuddcFlushErrorCleanupWorkItem(devCtx);
}

_Use_decl_annotations_
NTSTATUS
NuddcEvtDeviceReleaseHardware(
    WDFDEVICE    Device,
    WDFCMRESLIST ResourcesTranslated
)
{
    PNUDDC_DEVICE_CONTEXT devCtx = NuddcGetDeviceContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PAGED_CODE();

    WriteRelease(&devCtx->HardwarePresent, 0);
    WriteRelease(&devCtx->DeviceInD0, 0);
    (void)KeSetEvent(&devCtx->HwAbortEvent, IO_NO_INCREMENT, FALSE);

    NuddcAcquireControlLock(devCtx);
    NuddcStreamStopAndDrain(devCtx, FALSE, TRUE, FALSE, FALSE);
    NuddcInvalidatePpmCacheLocked(devCtx);
    NuddcReleaseControlLock(devCtx);

    /*
     * Flush ErrorCleanupWorkItem strictly OUTSIDE ControlLock after 100% of URBs
     * are drained (zero new enqueues possible) and strictly BEFORE PoDeletePowerRequest.
     */
    NuddcFlushErrorCleanupWorkItem(devCtx);

    NuddcAcquireControlLock(devCtx);

    if (devCtx->PowerRequest != NULL) {
        if (devCtx->SystemPowerRequestActive) {
            (void)PoClearPowerRequest(devCtx->PowerRequest, PowerRequestSystemRequired);
            devCtx->SystemPowerRequestActive = FALSE;
        }
        PoDeletePowerRequest(devCtx->PowerRequest);
        devCtx->PowerRequest = NULL;
    }

    if (devCtx->HasBusInterface) {
        if (devCtx->BusInterface.InterfaceDereference != NULL) {
            devCtx->BusInterface.InterfaceDereference(devCtx->BusInterface.BusContext);
        }
        NuddcZeroMemScalar(&devCtx->BusInterface, sizeof(devCtx->BusInterface));
        devCtx->HasBusInterface = FALSE;
    }

    devCtx->AcInterface             = NULL;
    devCtx->AsOutInterface          = NULL;
    NuddcCtrlClearActivePipes(devCtx);
    devCtx->HardwareClockRateHz     = 0U;
    devCtx->LastClockVerifiedQpc    = 0ULL;
    devCtx->LastClockVerifiedRateHz = 0U;
    devCtx->ChainedMdlsSupported    = FALSE;

    NuddcReleaseControlLock(devCtx);
    return STATUS_SUCCESS;
}
