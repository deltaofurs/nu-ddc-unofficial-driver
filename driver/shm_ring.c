/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * shm_ring.c - Safe kernel-owned Section-backed shared memory lifecycle:
 *   - Pagefile-backed SEC_COMMIT kernel Section object mapped into caller via
 *     ZwMapViewOfSection (safe MM VAD refcounting: zero 0x76/0xCB/0x1A/0x4E BSOD
 *     and zero physical-page kernel UAF under handle inheritance, DuplicateHandle,
 *     NtTerminateProcess, process crash, or driver unload).
 *   - Dual-MDL separation over MmMapViewInSystemSpace:
 *       1. ShmPinMdl (Page 0..128, IoModifyAccess) -> non-paged NX SystemPTE VA (ShmKernelVa)
 *       2. ShmDmaMdl (Page 1..128, IoReadAccess)   -> hardware DMA isolation (USB DMA can
 *          never address Page 0) for True Zero-Copy Partial-MDL Isoch DMA.
 *   - Crash-safe EvtFileCleanup draining all URBs before unmapping/unlocking.
 */
#include "precomp.h"
#include "trace.h"
#include "shm_ring.h"
#include "uac2_ctrl.h"
#include "stream_engine.h"
#include "stream_logic.h"

C_ASSERT((NUDDC_RING_DATA_BYTES % PAGE_SIZE) == 0U && (NUDDC_RING_DATA_BYTES / PAGE_SIZE) == 128U);

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcShmClearSavedFormat(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);

_IRQL_requires_(PASSIVE_LEVEL)
_Success_(return >= 0)
static NTSTATUS
NuddcShmAllocAndLockMdl(
    _In_  PVOID Va,
    _In_  ULONG Bytes,
    _In_  LOCK_OPERATION Operation,
    _Outptr_result_nullonfailure_ PMDL* OutMdl
);

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, NuddcShmClearSavedFormat)
#pragma alloc_text(PAGE, NuddcShmAllocAndLockMdl)
#pragma alloc_text(PAGE, NuddcShmOpenStreamInCallerContext)
#pragma alloc_text(PAGE, NuddcShmUpdateFormatMeta)
#pragma alloc_text(PAGE, NuddcShmResetRingIndices)
#pragma alloc_text(PAGE, NuddcEvtFileCleanup)
#endif

_IRQL_requires_(PASSIVE_LEVEL)
_Success_(return >= 0)
static NTSTATUS
NuddcShmAllocAndLockMdl(
    _In_  PVOID Va,
    _In_  ULONG Bytes,
    _In_  LOCK_OPERATION Operation,
    _Outptr_result_nullonfailure_ PMDL* OutMdl
)
{
    PMDL     mdl;
    BOOLEAN  locked = FALSE;
    NTSTATUS status = STATUS_SUCCESS;

    PAGED_CODE();

    *OutMdl = NULL;
    mdl = IoAllocateMdl(Va, Bytes, FALSE, FALSE, NULL);
    if (mdl == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    __try {
        MmProbeAndLockPages(mdl, KernelMode, Operation);
        locked = TRUE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        status = GetExceptionCode();
        locked = FALSE;
    }

    if (!locked) {
        IoFreeMdl(mdl);
        return NT_SUCCESS(status) ? STATUS_INSUFFICIENT_RESOURCES : status;
    }

    *OutMdl = mdl;
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
static void
NuddcShmClearSavedFormat(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PAGED_CODE();

    DevCtx->Shm.FormatConfigured        = FALSE;
    DevCtx->Shm.ConfiguredRateHz        = 0U;
    DevCtx->Shm.ConfiguredFormatTag     = NUDDC_FMT_NONE;
    DevCtx->Shm.ConfiguredBufferFrames  = 0U;
    DevCtx->Shm.ConfiguredSilenceWord   = NUDDC_SILENCE_WORD_PCM;
    DevCtx->Shm.ConfiguredRingCapFrames = NUDDC_RING_CAPACITY_FRAMES;
    RtlZeroMemory(&DevCtx->Shm.ConfiguredAltCap, sizeof(DevCtx->Shm.ConfiguredAltCap));
}

/* Non-paged SpinLock helpers so PAGE-resident SHM lifecycle code never runs at DISPATCH_LEVEL */
_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcShmCommitLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ PVOID KernelVa,
    _In_ PMDL DmaMdl,
    _In_ PKEVENT NotifyEvent,
    _In_ BOOLEAN IsContiguous,
    _In_ BOOLEAN IsBelow4GB
)
{
    PNUDDC_HOT_RUNTIME hot = DevCtx->Hot;
    KIRQL              oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    DevCtx->Shm.NotifyEvent      = NotifyEvent;
    DevCtx->Shm.ShmKernelVa      = KernelVa;
    DevCtx->Shm.ShmDmaMdl        = DmaMdl;
    DevCtx->Shm.ShmIsContiguous  = IsContiguous;
    DevCtx->Shm.ShmIsBelow4GB    = IsBelow4GB;
    DevCtx->Shm.FormatConfigured = FALSE;
    DevCtx->Shm.ConfiguredRateHz = 0U;
    hot->Engine.ShmUrbMetaDirty  = 1U;
    NuddcPublishTuningToShmLocked(DevCtx, TRUE);
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static __declspec(noinline) void
NuddcShmDetachLocked(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_  BOOLEAN ClearEngineFormat,
    _Outptr_result_maybenull_ PMDL* OutDmaMdl,
    _Outptr_result_maybenull_ PKEVENT* OutNotifyEvent
)
{
    PNUDDC_HOT_RUNTIME   hot = DevCtx->Hot;
    PNUDDC_STREAM_ENGINE eng = &hot->Engine;
    KIRQL                oldIrql;

    KeAcquireSpinLock(&hot->LockLine.SpinLock, &oldIrql);
    *OutDmaMdl                  = DevCtx->Shm.ShmDmaMdl;
    *OutNotifyEvent             = DevCtx->Shm.NotifyEvent;
    DevCtx->Shm.ShmKernelVa     = NULL;
    DevCtx->Shm.ShmDmaMdl       = NULL;
    DevCtx->Shm.NotifyEvent     = NULL;
    DevCtx->Shm.ShmIsContiguous  = FALSE;
    DevCtx->Shm.ShmIsBelow4GB    = FALSE;
    DevCtx->Shm.FormatConfigured = FALSE;
    DevCtx->Shm.ConfiguredRateHz = 0U;
    if (ClearEngineFormat) {
        eng->SampleRateHz        = 0U;
        eng->FormatTag           = NUDDC_FMT_NONE;
        eng->AsioBufferFrames    = 0U;
        eng->ActiveRateSlot      = -1;
        eng->ActiveRingCapFrames = NUDDC_RING_CAPACITY_FRAMES;
        eng->ActiveRingMask      = NUDDC_RING_MASK;
    }
    KeReleaseSpinLock(&hot->LockLine.SpinLock, oldIrql);
}

_IRQL_requires_(PASSIVE_LEVEL)
VOID
NuddcShmOpenStreamInCallerContext(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request
)
{
    PNUDDC_DEVICE_CONTEXT  DevCtx          = NuddcGetDeviceContext(Device);
    WDFFILEOBJECT          FileObject      = WdfRequestGetFileObject(Request);
    BOOLEAN                Is32BitProcess  = WdfRequestIsFrom32BitProcess(Request);
    NUDDC_OPEN_STREAM_IN*  InParams        = NULL;
    NUDDC_OPEN_STREAM_OUT* OutParams       = NULL;
    size_t                 inLen           = 0;
    size_t                 outLen          = 0;
    NTSTATUS               status          = STATUS_SUCCESS;
    HANDLE                 eventHandle     = NULL;
    PKEVENT                notifyEvent     = NULL;
    HANDLE                 sectionHandle   = NULL;
    PVOID                  sectionObj      = NULL;
    PVOID                  sectionSystemVa = NULL;
    PVOID                  kernelVa        = NULL;
    PMDL                   pinMdl          = NULL;
    PMDL                   dmaMdl          = NULL;
    PVOID                  userVa          = NULL;
    PEPROCESS              ownerProc       = NULL;
    NUDDC_SHM_HEADER*      hdr             = NULL;
    BOOLEAN                claimed         = FALSE;
    BOOLEAN                isContiguous    = FALSE;
    BOOLEAN                isBelow4GB      = FALSE;
    OBJECT_ATTRIBUTES      oa;
    LARGE_INTEGER          maxSize;
    SIZE_T                 viewSize        = 0;
    SIZE_T                 sysViewSize     = 0;
    NUDDC_OPEN_STREAM_IN   reqIn;

    PAGED_CODE();

    if (FileObject == NULL) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }

    status = WdfRequestRetrieveInputBuffer(
        Request,
        sizeof(NUDDC_OPEN_STREAM_IN),
        (PVOID*)&InParams,
        &inLen
    );
    if (!NT_SUCCESS(status) || InParams == NULL || inLen < sizeof(NUDDC_OPEN_STREAM_IN)) {
        WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status);
        return;
    }

    status = WdfRequestRetrieveOutputBuffer(
        Request,
        sizeof(NUDDC_OPEN_STREAM_OUT),
        (PVOID*)&OutParams,
        &outLen
    );
    if (!NT_SUCCESS(status) || OutParams == NULL || outLen < sizeof(NUDDC_OPEN_STREAM_OUT)) {
        WdfRequestComplete(Request, NT_SUCCESS(status) ? STATUS_BUFFER_TOO_SMALL : status);
        return;
    }

    /*
     * METHOD_BUFFERED IOCTLs alias InParams and OutParams to the same SystemBuffer.
     * Copy InParams to a stack local BEFORE zeroing OutParams!
     */
    RtlCopyMemory(&reqIn, InParams, sizeof(reqIn));
    RtlZeroMemory(OutParams, sizeof(*OutParams));

    if (reqIn.AbiVersion != NUDDC_ABI_VERSION) {
        WdfRequestComplete(Request, STATUS_REVISION_MISMATCH);
        return;
    }
    if (reqIn.NotifyEventHandle == 0ULL) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    /* Validate and normalize 32-bit WoW64 vs native 64-bit Win32 event handle */
    if (Is32BitProcess) {
        if ((reqIn.NotifyEventHandle >> 32) != 0ULL) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        eventHandle = ULongToHandle((ULONG)reqIn.NotifyEventHandle);
    } else {
        eventHandle = (HANDLE)(ULONG_PTR)reqIn.NotifyEventHandle;
    }

    NuddcAcquireControlLock(DevCtx);

    {
        PNUDDC_FILE_CONTEXT fctx = NuddcGetFileContext(FileObject);
        if (fctx != NULL && fctx->CleanedUp != FALSE) {
            status = STATUS_FILE_CLOSED;
            goto Exit;
        }
    }

    if (!NuddcCleanupAsyncErrorIfStaleLocked(DevCtx, FALSE)) {
        status = STATUS_DEVICE_REMOVED;
        goto Exit;
    }

    /* Reject ASIO open cleanly while WASAPI actively owns the USB streaming engine */
    if (ReadAcquire(&DevCtx->ActiveStreamOwner) == NUDDC_OWNER_WASAPI) {
        status = STATUS_DEVICE_BUSY;
        goto Exit;
    }

    /* Enforce strict single ASIO stream owner while allowing concurrent CLI handles */
    if (InterlockedCompareExchangePointer(
            (PVOID volatile*)&DevCtx->Shm.StreamOwnerFile,
            FileObject,
            NULL) != NULL) {
        status = STATUS_SHARING_VIOLATION;
        goto Exit;
    }
    claimed = TRUE;

    /* Validate and reference caller's Win32 notification event handle */
    status = ObReferenceObjectByHandle(
        eventHandle,
        EVENT_MODIFY_STATE,
        *ExEventObjectType,
        UserMode,
        (PVOID*)&notifyEvent,
        NULL
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("ObReferenceObjectByHandle(NotifyEvent) failed: 0x%08X", status);
        goto Exit;
    }

    /*
     * Allocate a kernel-owned pagefile-backed Section (528,384 B = 129 demand-zero
     * pages). Mapping via ZwMapViewOfSection guarantees Windows MM VAD refcounting
     * across process exit, handle inheritance, DuplicateHandle, and NtTerminateProcess.
     */
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    maxSize.QuadPart = (LONGLONG)NUDDC_SHM_TOTAL_BYTES;

    status = ZwCreateSection(
        &sectionHandle,
        SECTION_MAP_READ | SECTION_MAP_WRITE,
        &oa,
        &maxSize,
        PAGE_READWRITE,
        SEC_COMMIT,
        NULL
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("ZwCreateSection(%u) failed: 0x%08X",
            (unsigned)NUDDC_SHM_TOTAL_BYTES, status);
        goto Exit;
    }

    status = ObReferenceObjectByHandle(
        sectionHandle,
        SECTION_MAP_READ | SECTION_MAP_WRITE,
        NULL,
        KernelMode,
        &sectionObj,
        NULL
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("ObReferenceObjectByHandle(Section) failed: 0x%08X", status);
        goto Exit;
    }

    /* Map Section view into caller process user address space */
    userVa   = NULL;
    viewSize = NUDDC_SHM_TOTAL_BYTES;
    status = ZwMapViewOfSection(
        sectionHandle,
        ZwCurrentProcess(),
        &userVa,
        0,
        NUDDC_SHM_TOTAL_BYTES,
        NULL,
        &viewSize,
        ViewUnmap,
        0UL,
        PAGE_READWRITE
    );
    if (!NT_SUCCESS(status)) {
        userVa = NULL;
        NUDDC_LOG_ERR("ZwMapViewOfSection(User) failed: 0x%08X", status);
        goto Exit;
    }

    /* Close kernel section handle immediately; sectionObj holds the lifetime reference */
    (void)ZwClose(sectionHandle);
    sectionHandle = NULL;

    if (userVa == NULL || viewSize < NUDDC_SHM_TOTAL_BYTES) {
        NUDDC_LOG_ERR("ZwMapViewOfSection(User) invalid view: va=%p size=%Iu", userVa, viewSize);
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Exit;
    }

    if (Is32BitProcess && (((uint64_t)(ULONG_PTR)userVa) >> 32) != 0ULL) {
        NUDDC_LOG_ERR("32-bit WoW64 caller received >4GB VA: %p", userVa);
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Exit;
    }

    /* Map Section into system space so we can lock and obtain a non-paged NX SystemPTE VA */
    sysViewSize = NUDDC_SHM_TOTAL_BYTES;
    status = MmMapViewInSystemSpace(sectionObj, &sectionSystemVa, &sysViewSize);
    if (!NT_SUCCESS(status)) {
        sectionSystemVa = NULL;
        NUDDC_LOG_ERR("MmMapViewInSystemSpace failed: 0x%08X", status);
        goto Exit;
    }
    if (sectionSystemVa == NULL ||
        sysViewSize < NUDDC_SHM_TOTAL_BYTES ||
        (((ULONG_PTR)sectionSystemVa) & (PAGE_SIZE - 1)) != 0) {
        NUDDC_LOG_ERR("MmMapViewInSystemSpace invalid view: va=%p size=%Iu",
            sectionSystemVa, sysViewSize);
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Exit;
    }

    /* MDL 1: Pin Page 0..128 in RAM and obtain non-paged NX SystemPTE VA for DPC CPU access */
    status = NuddcShmAllocAndLockMdl(sectionSystemVa, NUDDC_SHM_TOTAL_BYTES, IoModifyAccess, &pinMdl);
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("NuddcShmAllocAndLockMdl(pinMdl) failed: 0x%08X", status);
        goto Exit;
    }

    kernelVa = MmGetSystemAddressForMdlSafe(pinMdl, NormalPagePriority | MdlMappingNoExecute);
    if (kernelVa == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Exit;
    }
    if ((((ULONG_PTR)kernelVa) & (PAGE_SIZE - 1)) != 0) {
        NUDDC_LOG_ERR("SHM kernelVa not page-aligned: %p", kernelVa);
        status = STATUS_INTERNAL_ERROR;
        goto Exit;
    }

    /*
     * MDL 2: Dedicated DMA source MDL covering Page 1..128 (524,288 B ring data ONLY).
     * Hardware DMA isolation: USB xHCI DMA can NEVER address Page 0 metadata.
     */
    status = NuddcShmAllocAndLockMdl(
        ((PUCHAR)sectionSystemVa) + NUDDC_SHM_HEADER_BYTES,
        NUDDC_RING_DATA_BYTES,
        IoReadAccess,
        &dmaMdl
    );
    if (!NT_SUCCESS(status)) {
        NUDDC_LOG_ERR("NuddcShmAllocAndLockMdl(dmaMdl) failed: 0x%08X", status);
        goto Exit;
    }

    /* Inspect all 128 DMA PFNs to accurately compute contiguous / <4GB diagnostic flags */
    {
        const PFN_NUMBER* pfnArray = MmGetMdlPfnArray(dmaMdl);
        const ULONG       pfnCount = (ULONG)(NUDDC_RING_DATA_BYTES / PAGE_SIZE);
        ULONG             pfnIdx;

        isContiguous = TRUE;
        isBelow4GB   = TRUE;
        for (pfnIdx = 0UL; pfnIdx < pfnCount; ++pfnIdx) {
            if ((uint64_t)pfnArray[pfnIdx] >= 0x100000ULL) {
                isBelow4GB = FALSE;
            }
            if (pfnIdx > 0UL && pfnArray[pfnIdx] != (pfnArray[pfnIdx - 1UL] + (PFN_NUMBER)1)) {
                isContiguous = FALSE;
            }
        }
    }

    ownerProc = PsGetCurrentProcess();
    ObReferenceObject(ownerProc);

    /* Initialize Page 0 metadata header via non-paged SystemPTE mapping (zero-filled page) */
    NuddcZeroMemScalar(kernelVa, NUDDC_SHM_HEADER_BYTES);
    hdr = (NUDDC_SHM_HEADER*)kernelVa;
    hdr->Meta.Magic              = NUDDC_ABI_MAGIC;
    hdr->Meta.AbiVersion         = NUDDC_ABI_VERSION;
    hdr->Meta.RingCapacityFrames = NUDDC_RING_CAPACITY_FRAMES;
    hdr->Meta.RingMask           = NUDDC_RING_MASK;
    hdr->Meta.FrameStrideBytes   = NUDDC_FRAME_STRIDE_BYTES;
    hdr->Meta.AsioBufferFrames   = 1024U;
    hdr->Meta.Channels           = NUDDC_CHANNELS;
    hdr->Meta.QpcFrequencyHz     = DevCtx->Hot->Engine.QpcFreqHz;

    hdr->Producer.NotifyThreshold    = 1024U;
    hdr->Producer.ActiveAsioCpuIndex = NUDDC_DEFAULT_ASIO_CPU;

    hdr->Consumer.StreamState      = NUDDC_STATE_OPENED;
    hdr->Consumer.RequestedAsioCpu = NUDDC_CPU_UNCHANGED;

    DevCtx->Shm.OwnerProcess    = ownerProc;
    DevCtx->Shm.SectionObject   = sectionObj;
    DevCtx->Shm.SectionSystemVa = sectionSystemVa;
    DevCtx->Shm.ShmPinMdl       = pinMdl;
    NuddcShmClearSavedFormat(DevCtx);

    NuddcShmCommitLocked(DevCtx, kernelVa, dmaMdl, notifyEvent, isContiguous, isBelow4GB);
    InterlockedExchangePointer(&DevCtx->Shm.ShmUserVa, userVa);

    WriteRelease(&DevCtx->StreamState, NUDDC_STATE_OPENED);

    OutParams->ShmUserVa          = (uint64_t)(ULONG_PTR)userVa;
    OutParams->ShmTotalBytes      = NUDDC_SHM_TOTAL_BYTES;
    OutParams->RingOffsetBytes    = NUDDC_SHM_HEADER_BYTES;
    OutParams->RingCapacityFrames = NUDDC_RING_CAPACITY_FRAMES;
    OutParams->Reserved           = 0U;

    NUDDC_LOG_INFO("OPEN_STREAM succeeded: UserVA=%p Contig=%u Below4GB=%u OwnerProc=%p",
        userVa, (unsigned)isContiguous, (unsigned)isBelow4GB, ownerProc);

    NuddcReleaseControlLock(DevCtx);
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(NUDDC_OPEN_STREAM_OUT));
    return;

Exit:
    if (dmaMdl != NULL) {
        MmUnlockPages(dmaMdl);
        IoFreeMdl(dmaMdl);
    }
    if (pinMdl != NULL) {
        MmUnlockPages(pinMdl);
        IoFreeMdl(pinMdl);
    }
    if (sectionSystemVa != NULL) {
        (void)MmUnmapViewInSystemSpace(sectionSystemVa);
    }
    if (userVa != NULL) {
        (void)ZwUnmapViewOfSection(ZwCurrentProcess(), userVa);
    }
    if (sectionHandle != NULL) {
        (void)ZwClose(sectionHandle);
    }
    if (sectionObj != NULL) {
        ObDereferenceObject(sectionObj);
    }
    if (notifyEvent != NULL) {
        ObDereferenceObject(notifyEvent);
    }
    if (claimed) {
        InterlockedExchangePointer((PVOID volatile*)&DevCtx->Shm.StreamOwnerFile, NULL);
    }

    NuddcReleaseControlLock(DevCtx);
    WdfRequestComplete(Request, status);
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcShmUpdateFormatMeta(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t SampleRateHz,
    _In_ uint32_t FormatTag,
    _In_ uint32_t AsioBufferFrames,
    _In_ uint32_t SilenceWord,
    _In_ uint32_t RingCapacityFrames
)
{
    NUDDC_SHM_HEADER* hdr = (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa;

    PAGED_CODE();

    if (hdr == NULL) {
        return;
    }

    if (RingCapacityFrames < 4096U ||
        RingCapacityFrames > NUDDC_RING_CAPACITY_FRAMES ||
        (RingCapacityFrames & (RingCapacityFrames - 1U)) != 0U) {
        RingCapacityFrames = NUDDC_RING_CAPACITY_FRAMES;
    }

    hdr->Meta.RingCapacityFrames = RingCapacityFrames;
    hdr->Meta.RingMask           = RingCapacityFrames - 1U;
    hdr->Meta.SampleRateHz       = SampleRateHz;
    hdr->Meta.FormatTag          = FormatTag;
    hdr->Meta.AsioBufferFrames   = AsioBufferFrames;
    hdr->Meta.SilenceWord        = SilenceWord;

    hdr->Producer.NotifyThreshold = AsioBufferFrames;

    /* Consumer ActiveUrbMs / ActiveQueueCount / RequestedSimdMode / ActiveTuningGen
     * are synchronized under SpinLock by NuddcStreamCommitFormatLocked. */
    WriteRelease((volatile LONG*)&hdr->Consumer.StreamState, NUDDC_STATE_READY);
}

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcShmResetRingIndices(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    PNUDDC_STREAM_ENGINE eng = &DevCtx->Hot->Engine;
    NUDDC_SHM_HEADER*    hdr = (NUDDC_SHM_HEADER*)DevCtx->Shm.ShmKernelVa;

    PAGED_CODE();

    if (hdr == NULL) {
        return;
    }

    /* Reset consumer counters atomically under a single S-2 TimingSeq seqlock bracket
     * while preserving any producer preroll written prior to START. */
    eng->PresentedFrames = 0ULL;
    eng->ShmUrbMetaDirty = 1U;
    {
        uint32_t tSeq = eng->TimingSeq;
        uint32_t oddSeq;
        uint32_t evenSeq;

        tSeq   += (tSeq & 1U);
        oddSeq  = tSeq + 1U;
        evenSeq = tSeq + 2U;

        WriteNoFence((volatile LONG*)&hdr->Consumer.TimingSeq, (LONG)oddSeq);
        _ReadWriteBarrier();
        WriteNoFence64((volatile LONG64*)&hdr->Consumer.ReadFrameIndex, 0LL);
        WriteNoFence64((volatile LONG64*)&hdr->Consumer.SubmittedFrameIndex, 0LL);
        WriteNoFence64((volatile LONG64*)&hdr->Consumer.PresentedFrames, 0LL);
        WriteNoFence64((volatile LONG64*)&hdr->Consumer.LastDpcQpcTicks, 0LL);
        WriteNoFence((volatile LONG*)&hdr->Consumer.XrunCount, 0L);
        WriteRelease((volatile LONG*)&hdr->Consumer.TimingSeq, (LONG)evenSeq);
        eng->TimingSeq = evenSeq;
    }

    hdr->LiveTelem.FbLast16_16     = 0U;
    hdr->LiveTelem.FbInCapture     = 1U;
    hdr->LiveTelem.FbSmoothed32_32 = 0ULL;
    hdr->LiveTelem.DpcLastUs       = 0U;
    hdr->LiveTelem.DpcMaxUs        = 0U;
    hdr->LiveTelem.RingFillFrames  = 0U;
    hdr->LiveTelem.DroppedPackets  = 0U;
}

/*
 * EvtFileCleanup: Guaranteed to execute even when the ASIO host crashes or is
 * terminated with taskkill /f. Stops & drains all URBs (and prepares all PartialMdls)
 * BEFORE unmapping the Section view, unlocking MDLs, or releasing SectionObject.
 */
_Use_decl_annotations_
VOID
NuddcEvtFileCleanup(
    WDFFILEOBJECT FileObject
)
{
    WDFDEVICE             device;
    PNUDDC_DEVICE_CONTEXT devCtx;
    PVOID                 userVa;
    PVOID                 sectionObj;
    PVOID                 sectionSystemVa;
    PMDL                  pinMdl;
    PMDL                  dmaMdl;
    PKEVENT               notifyEvent;
    PEPROCESS             ownerProc;
    BOOLEAN               canTalkToHw;

    PAGED_CODE();

    if (FileObject == NULL) {
        return;
    }

    device = WdfFileObjectGetDevice(FileObject);
    devCtx = NuddcGetDeviceContext(device);
    if (devCtx == NULL) {
        return;
    }

    /*
     * Acquire ControlLock FIRST, then mark FileObject CleanedUp and
     * auto-release any TelemetryLease under non-paged SpinLock (ControlLock ->
     * SpinLock global order). Prevents concurrent OPEN_STREAM or
     * SET_TELEMETRY_LEASE(1) on this handle from racing past EvtFileCleanup.
     */
    NuddcAcquireControlLock(devCtx);
    NuddcStreamCleanupFileLocked(devCtx, FileObject);

    if (devCtx->Shm.StreamOwnerFile != FileObject) {
        /* Closing a non-owner CLI/telemetry handle: leave active stream untouched */
        NuddcReleaseControlLock(devCtx);
        return;
    }

    NUDDC_LOG_INFO("EvtFileCleanup for ASIO stream owner FileObject=%p", FileObject);

    /*
     * Step 1: Stop & drain USB engine when ASIO owns it, or return IF 1 to Alt 0
     * if ASIO left Alt 1 active without START. Never disturb active WASAPI.
     */
    {
        LONG activeOwner = ReadAcquire(&devCtx->ActiveStreamOwner);
        if (activeOwner != NUDDC_OWNER_WASAPI) {
            canTalkToHw = (ReadAcquire(&devCtx->HardwarePresent) != 0 &&
                           ReadAcquire(&devCtx->DeviceInD0) != 0) ? TRUE : FALSE;
            if (activeOwner == NUDDC_OWNER_ASIO) {
                NuddcStreamStopAndDrain(devCtx, canTalkToHw, FALSE, FALSE, FALSE);
            } else {
                if (devCtx->Hot->Engine.PoolAllocated != 0U && !devCtx->Ks.StreamOpen) {
                    NuddcStreamFreePools(devCtx);
                }
                if (canTalkToHw &&
                    devCtx->AsOutInterface != NULL &&
                    devCtx->CurrentAsAltSetting != 0U) {
                    (void)NuddcCtrlSelectAsAltSetting(devCtx, 0U, NULL);
                }
            }
        }
    }

    /* Step 2: Atomically claim UserVA & Section state and detach SHM pointers under SpinLock */
    userVa          = InterlockedExchangePointer(&devCtx->Shm.ShmUserVa, NULL);
    sectionObj      = devCtx->Shm.SectionObject;
    sectionSystemVa = devCtx->Shm.SectionSystemVa;
    pinMdl          = devCtx->Shm.ShmPinMdl;
    ownerProc       = devCtx->Shm.OwnerProcess;

    {
        BOOLEAN clearEngFmt = (ReadAcquire(&devCtx->ActiveStreamOwner) != NUDDC_OWNER_WASAPI)
                            ? TRUE : FALSE;
        NuddcShmDetachLocked(devCtx, clearEngFmt, &dmaMdl, &notifyEvent);
        if (clearEngFmt) {
            NuddcStreamReclampIdleTuning(devCtx, FALSE);
        }
    }

    devCtx->Shm.SectionObject   = NULL;
    devCtx->Shm.SectionSystemVa = NULL;
    devCtx->Shm.ShmPinMdl       = NULL;
    devCtx->Shm.OwnerProcess    = NULL;

    /*
     * Step 3: Unmap the user-mode Section view ONLY in the owning process context.
     * NEVER call KeStackAttachProcess or MmUnmapLockedPages on userVa: if cleanup
     * runs from another process (handle inheritance / DuplicateHandle), Windows MM
     * keeps the Section pages isolated from kernel pool via ownerProc's Section VAD
     * and cleanly tears down that VAD on owner process exit.
     */
    if (userVa != NULL && ownerProc != NULL && PsGetCurrentProcess() == ownerProc) {
        (void)ZwUnmapViewOfSection(ZwCurrentProcess(), userVa);
    }

    /*
     * Step 4: Unlock & free DMA MDL and Pin MDL (MmUnlockPages(pinMdl) also unmaps
     * ShmKernelVa's SystemPTE mapping), unmap system view, and dereference kernel objects.
     */
    if (dmaMdl != NULL) {
        MmUnlockPages(dmaMdl);
        IoFreeMdl(dmaMdl);
    }
    if (pinMdl != NULL) {
        MmUnlockPages(pinMdl);
        IoFreeMdl(pinMdl);
    }
    if (sectionSystemVa != NULL) {
        (void)MmUnmapViewInSystemSpace(sectionSystemVa);
    }
    if (sectionObj != NULL) {
        ObDereferenceObject(sectionObj);
    }
    if (notifyEvent != NULL) {
        ObDereferenceObject(notifyEvent);
    }
    if (ownerProc != NULL) {
        ObDereferenceObject(ownerProc);
    }

    NuddcShmClearSavedFormat(devCtx);

    if (ReadAcquire(&devCtx->ActiveStreamOwner) != NUDDC_OWNER_WASAPI) {
        WriteRelease(&devCtx->StreamState, NUDDC_STATE_CLOSED);
    }

    /* Release single ASIO stream owner slot last */
    InterlockedExchangePointer((PVOID volatile*)&devCtx->Shm.StreamOwnerFile, NULL);

    NuddcReleaseControlLock(devCtx);
}
