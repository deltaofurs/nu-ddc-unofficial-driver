/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * driver.h - Core KMDF 1.31 device context, page-aligned 64B-isolated hot runtime,
 * lifecycle, and module interfaces.
 */
#pragma once

#include "precomp.h"

/* Custom device setup class GUID (instantiated in guids.c) */
EXTERN_C const GUID GUID_DEVCLASS_NUDDC;

/* Isoch OUT & Feedback IN fixed pool dimensions */
#define NUDDC_URB_SIZE_VARIANTS         5U    /* OUT UrbMs in {1, 2, 4, 8, 16} => 8..128 packets */
#define NUDDC_FB_SIZE_VARIANTS          3U    /* FB FbUrbMs in {4, 8, 16} => 4, 8, 16 packets */
#define NUDDC_OUT_URB_SLOTS             NUDDC_MAX_QUEUE_COUNT /* 6 pre-allocated slots */
#define NUDDC_FB_URB_SLOTS              2U    /* 2 rotating Feedback IN URBs */
#define NUDDC_FB_DMA_BUF_BYTES          64U   /* Single 64B cache line accommodates up to 16 * 4B */
#define NUDDC_FB_WINDOW_DEDUP_MS        16U   /* Mandatory 16 ms XMOS feedback dedup window (62.5 Hz) */
#define NUDDC_FB_SPARSE_STRIDE_MS       16U   /* Sparse 1-pkt Explicit-StartFrame FB stride (62.5 Hz) */
#define NUDDC_FB_SPARSE_MAX_ZERO_LEN    4U    /* Consecutive pktLen==0 limit before auto-fallback */
#define NUDDC_MAX_CONSEC_BAD_START      16U   /* Auto safe-stop threshold on BAD_START_FRAME */
#define NUDDC_MAX_CONSEC_URB_ERRS       8U    /* Generic consecutive URB error auto-stop limit */
#define NUDDC_MIN_REMAINING_STACK_BYTES 6144U /* Stack guard replacing atomic SubmitRecursionDepth */

C_ASSERT(NUDDC_OUT_URB_SLOTS == 6U);

/* Packed 64-bit WASAPI producer state bitfields (NUDDC_KS_PRODUCER_LINE.WriteStatePacked) */
#define NUDDC_KS_WSTATE_FRAMES_MASK  0x00003FFFFFFFFFFFULL /* Bits [45:0]: ValidWriteFrames */
#define NUDDC_KS_WSTATE_EOS_BIT      (1ULL << 46)          /* Bit  [46]:   EosReceived */
#define NUDDC_KS_WSTATE_PKTMODE_BIT  (1ULL << 47)          /* Bit  [47]:   PacketModeActive */
#define NUDDC_KS_WSTATE_EPOCH_SHIFT  48U                   /* Bits [63:48]: 16-bit ResetEpoch */

typedef struct _NUDDC_DEVICE_CONTEXT NUDDC_DEVICE_CONTEXT, *PNUDDC_DEVICE_CONTEXT;
typedef struct _NUDDC_HOT_RUNTIME    NUDDC_HOT_RUNTIME,    *PNUDDC_HOT_RUNTIME;

/* Dedicated 64B cache line for Engine SpinLock (never shares a line with ActiveTuning) */
typedef struct NUDDC_ALIGN64 _NUDDC_LOCK_LINE {
    KSPIN_LOCK SpinLock;
    uint8_t    Pad[56];
} NUDDC_LOCK_LINE;
C_ASSERT(sizeof(NUDDC_LOCK_LINE) == 64);

/* Dedicated 64B cache line for URB drain reference count (defense-in-depth drain pin) */
typedef struct NUDDC_ALIGN64 _NUDDC_DRAIN_LINE {
    volatile LONG TotalActiveUrbCount; /* Running bias (1) + in-flight OUT + FB URBs */
    uint8_t       Pad[60];
} NUDDC_DRAIN_LINE;
C_ASSERT(sizeof(NUDDC_DRAIN_LINE) == 64);

/*
 * Dedicated 64B cache line for WASAPI position & metadata snapshot:
 *   - Single writer under LockLine.SpinLock (xHCI DPC + PASSIVE lifecycle transitions)
 *   - Lock-free seqlock reader on audio thread (GetPosition & SetWritePacket)
 */
typedef struct NUDDC_ALIGN64 _NUDDC_KS_POS_SNAPSHOT {
    volatile LONG Seq;                   /*  0.. 3: Seqlock counter (odd=writing, even=stable) */
    uint32_t      StreamToken;           /*  4.. 7: Active WaveRT stream handle cookie */
    uint64_t      CompletedFrames;       /*  8..15: Cumulative DMA-completed frames since STOP */
    uint64_t      CompletedPackets;      /* 16..23: Cumulative full WaveRT packets completed */
    uint64_t      LastCompletedQpcTicks; /* 24..31: QPC timestamp paired with CompletedFrames */
    uint32_t      PlayRingCursorFrames;  /* 32..35: Exact CompletedFrames % BufferFrames */
    uint32_t      WriteRingCursorFrames; /* 36..39: Exact Submitted/Play cursor (when running/stopped) */
    uint32_t      BufferFrames;          /* 40..43: WaveRT cyclic buffer frames */
    uint32_t      PacketFrames;          /* 44..47: BufferFrames / NotificationCount (0=Push) */
    uint16_t      ResetEpoch;            /* 48..49: Matches ProdLine.WriteStatePacked[63:48] */
    uint8_t       StreamOpen;            /* 50:     1 while WaveRT stream is open */
    uint8_t       BufferAttached;        /* 51:     1 while WaveRT cyclic buffer is attached */
    uint8_t       NotificationCount;     /* 52:     0=Push, 1..8=Event-driven */
    uint8_t       IsRunning;             /* 53:     1 while USB engine actively serves WASAPI */
    uint8_t       FrameStrideBytes;      /* 54:     4 (16-bit), 6 (24-bit packed), or 8 (32-bit) */
    uint8_t       StreamFaulted;         /* 55:     1 while WASAPI stream latched an async error */
    uint8_t       Reserved[8];           /* 56..63: Exact 64B cache line */
} NUDDC_KS_POS_SNAPSHOT, *PNUDDC_KS_POS_SNAPSHOT;
C_ASSERT(sizeof(NUDDC_KS_POS_SNAPSHOT) <= 64);
C_ASSERT(sizeof(NUDDC_KS_POS_SNAPSHOT) == 64);

/*
 * Dedicated 64B cache line for WASAPI SetWritePacket producer state:
 *   - Audio thread updates via epoch-checked 64-bit CAS (zero SpinLock contention)
 *   - xHCI DPC reads via single ReadAcquire64 inside NuddcPrepareOutSlotLocked
 */
typedef struct NUDDC_ALIGN64 _NUDDC_KS_PRODUCER_LINE {
    volatile LONG64 WriteStatePacked; /* ValidWriteFrames[45:0] | EOS[46] | PktMode[47] | Epoch[63:48] */
    uint8_t         Pad[56];
} NUDDC_KS_PRODUCER_LINE, *PNUDDC_KS_PRODUCER_LINE;
C_ASSERT(sizeof(NUDDC_KS_PRODUCER_LINE) == 64);

/* Dedicated 64B cache line for branchless SafeReadFrameIndex computation across all 6 OUT slots */
typedef struct NUDDC_ALIGN64 _NUDDC_ZC_LINE {
    uint64_t ZcStartFrames[NUDDC_OUT_URB_SLOTS]; /* 48B: ~0ULL when inactive/non-ZC */
    uint64_t Pad[2];                             /* 16B -> 64B exact */
} NUDDC_ZC_LINE;
C_ASSERT(sizeof(NUDDC_ZC_LINE) == 64);

/* Paired Isoch OUT URB variant (16B: keeps Mem & Ptr strictly on the same 64B cache line) */
typedef struct _NUDDC_OUT_URB_VARIANT {
    WDFMEMORY Mem;
    PURB      Ptr;
} NUDDC_OUT_URB_VARIANT;
C_ASSERT(sizeof(NUDDC_OUT_URB_VARIANT) == 16);

/* Single Isoch OUT URB slot (192B = 3 cache lines; CL0 is 100% self-contained for steady-state non-wrap Zero-Copy) */
typedef struct NUDDC_ALIGN64 _NUDDC_OUT_URB_SLOT {
    /* --- CL0 (0..63): All steady-state non-wrap Zero-Copy hot mutable + cached RO handles --- */
    ULONG_PTR             SubmitSp;            /*  0.. 7: Stack ptr at WdfRequestSend (0-call guard) */
    PNUDDC_DEVICE_CONTEXT DevCtx;              /*  8..15 */
    WDFREQUEST            Request;             /* 16..23 */
    PMDL                  PartialMdl;          /* 24..31: Primary Zero-Copy partial MDL */
    WDFMEMORY             ActiveUrbMem;        /* 32..39: Cached Urb[PoolIdxInFlight].Mem (0 CL1/CL2 reads steady-state) */
    PURB                  ActiveUrbPtr;        /* 40..47: Cached Urb[PoolIdxInFlight].Ptr (0 CL1/CL2 reads steady-state) */
    uint16_t              SubmittedFrames;     /* 48..49: <= 12288 (768 kHz * 16 ms) */
    uint8_t               SubmittedPackets;    /* 50:     <= 128 */
    uint8_t               UrbMsInFlight;       /* 51:     1..16 */
    uint8_t               SlotIndex;           /* 52:     0..5 */
    uint8_t               PoolIdxInFlight;     /* 53:     0..4 (variant cached in ActiveUrbMem/Ptr) */
    uint8_t               InUse;               /* 54 */
    uint8_t               UsedZeroCopy;        /* 55: 1 if PartialMdl is active */
    uint8_t               UsedChainedMdl;      /* 56: 1 if PartialMdl->Next=PartialMdl2 is active */
    uint8_t               UsedPreroll;         /* 57: 1 if rate-change digital-zero pre-roll URB */
    uint8_t               UsedPostroll;        /* 58: 1 if graceful click-free stop post-roll URB */
    uint8_t               SyncRecursionDepth;  /* 59: Sync completion nesting depth (0 in async DPC) */
    uint8_t               UsedExplicitFrame;   /* 60: 1 if submitted with Explicit StartFrame */
    uint8_t               ActiveUrbValid;      /* 61: 1 when ActiveUrbMem/Ptr match PoolIdxInFlight */
    uint8_t               DmaBufPages;         /* 62: Fallback DmaBuf size in 512B units (DmaBufPages << 9; 0 cold PoolOutBufBytes reads) */
    uint8_t               ReservedCl0;         /* 63: Exact 64B CL0 */
    /* --- CL1 & CL2 (64..191): Read-only after pool allocation (0 steady-state non-wrap ZC touches) --- */
    NUDDC_OUT_URB_VARIANT Urb[NUDDC_URB_SIZE_VARIANTS]; /* 64..143: 8,16,32,64,128-pkt paired URBs */
    PMDL                  PartialMdl2;         /* 144..151: Secondary wraparound chained partial MDL */
    PVOID                 DmaBuf;              /* 152..159: Rate-adaptive fallback copy buffer */
    PMDL                  DmaMdl;              /* 160..167: MDL for fallback DmaBuf */
    uint8_t               DmaBufIsContiguous;  /* 168: 1 if DmaBuf allocated contiguously (FreePools only) */
    uint8_t               CacheLinePad[23];    /* 169..191: Pad to 192B (3 cache lines) */
} NUDDC_OUT_URB_SLOT, *PNUDDC_OUT_URB_SLOT;
C_ASSERT(sizeof(NUDDC_OUT_URB_SLOT) == 192);
C_ASSERT(FIELD_OFFSET(NUDDC_OUT_URB_SLOT, SubmitSp) == 0);
C_ASSERT(FIELD_OFFSET(NUDDC_OUT_URB_SLOT, ActiveUrbValid) < 64);
C_ASSERT(FIELD_OFFSET(NUDDC_OUT_URB_SLOT, DmaBufPages) < 64);
C_ASSERT(FIELD_OFFSET(NUDDC_OUT_URB_SLOT, Urb) == 64);
C_ASSERT(FIELD_OFFSET(NUDDC_OUT_URB_SLOT, DmaBufIsContiguous) == 168);

/* Single Feedback IN URB slot (128B = 2 cache lines; CL0 is 100% self-contained for Sparse 1-pkt FB) */
typedef struct NUDDC_ALIGN64 _NUDDC_FB_URB_SLOT {
    /* --- CL0 (0..63): All Sparse 1-pkt FB hot mutable + hot RO fields (0 CL1 reads/writes in Sparse) --- */
    ULONG_PTR             SubmitSp;            /*  0.. 7: Stack ptr at WdfRequestSend (0-call guard) */
    uint32_t              StartFrameInFlight;  /*  8..11: Active Explicit StartFrame when in flight */
    uint8_t               FbMsInFlight;        /* 12: 16 for sparse, 4/8/16 for contiguous (<=255) */
    uint8_t               SubmittedPackets;    /* 13: 1 for sparse, 4/8/16 for contiguous (<=255) */
    uint8_t               InUse;               /* 14 */
    uint8_t               UsedExplicitFrame;   /* 15: 1 if submitted with Explicit StartFrame */
    uint8_t               UsedSparse1Pkt;      /* 16: 1 if submitted via SparseUrbPtr (1 pkt) */
    uint8_t               PoolIdxInFlight;     /* 17: Direct index into UrbMem[]/UrbPtr[] */
    uint8_t               SyncRecursionDepth;  /* 18: Sync completion nesting depth (0 in async DPC) */
    uint8_t               SlotIndex;           /* 19: 0..NUDDC_FB_URB_SLOTS-1 */
    uint16_t              DmaBufBytes;         /* 20..21: <= 1024 B */
    uint16_t              PacketStrideBytes;   /* 22..23: <= 64 B */
    PNUDDC_DEVICE_CONTEXT DevCtx;              /* 24..31 */
    WDFREQUEST            Request;             /* 32..39 */
    WDFMEMORY             SparseUrbMem;        /* 40..47: 1-packet Sparse FB Isoch URB memory */
    PURB                  SparseUrbPtr;        /* 48..55: Cached 1-packet Sparse FB URB pointer */
    PVOID                 DmaBuf;              /* 56..63: 64B-aligned slice inside FbDmaPage */
    /* --- CL1 (64..127): Contiguous FB only & init-only MDL (0 steady reads/writes in Sparse 1-pkt) --- */
    WDFMEMORY             UrbMem[NUDDC_FB_SIZE_VARIANTS]; /* 64..87: 4, 8, 16 packet URBs */
    PURB                  UrbPtr[NUDDC_FB_SIZE_VARIANTS]; /* 88..111: Cached URB pointers */
    PMDL                  DmaMdl;              /* 112..119 */
    uint8_t               ReplenishFailCount;  /* 120: Bounded peer-replenish retry counter (CL1) */
    uint8_t               CacheLinePad[7];     /* 121..127: Pad to 128B (2 cache lines) */
} NUDDC_FB_URB_SLOT, *PNUDDC_FB_URB_SLOT;
C_ASSERT(sizeof(NUDDC_FB_URB_SLOT) == 128);
C_ASSERT(FIELD_OFFSET(NUDDC_FB_URB_SLOT, SubmitSp) == 0);
C_ASSERT(FIELD_OFFSET(NUDDC_FB_URB_SLOT, DmaBuf) == 56);
C_ASSERT(FIELD_OFFSET(NUDDC_FB_URB_SLOT, UrbMem) == 64);
C_ASSERT(FIELD_OFFSET(NUDDC_FB_URB_SLOT, DmaMdl) == 112);

/* Shared memory & ASIO stream owner state (Section-backed + Dual-MDL: Pin vs Ring-only DMA) */
typedef struct _NUDDC_SHM_STATE {
    WDFFILEOBJECT volatile StreamOwnerFile; /* Strict single ASIO handle owner */
    PEPROCESS              OwnerProcess;    /* Referenced owning EPROCESS */
    PKEVENT                NotifyEvent;     /* Referenced user Win32 event */
    PVOID                  SectionObject;   /* Referenced kernel-owned Section object */
    PVOID                  SectionSystemVa; /* MmMapViewInSystemSpace base VA (Page 0..128) */
    PVOID                  ShmKernelVa;     /* Non-paged SystemPTE VA from ShmPinMdl (528,384 B) */
    PMDL                   ShmPinMdl;       /* Locked MDL pinning Page 0..128 (IoModifyAccess) */
    PMDL                   ShmDmaMdl;       /* Dedicated DMA source MDL (Page 1..128, IoReadAccess) */
    PVOID volatile         ShmUserVa;       /* UserMode Section view VA (atomically cleared) */
    BOOLEAN                ShmIsContiguous; /* TRUE if all 128 DMA PFNs are physically contiguous */
    BOOLEAN                ShmIsBelow4GB;   /* TRUE if all 128 DMA PFNs are physically < 4 GB */
    /* Saved ASIO format so ASIO can resume after an intervening WASAPI session */
    BOOLEAN                FormatConfigured;
    uint32_t               ConfiguredRateHz;
    uint32_t               ConfiguredFormatTag;
    uint32_t               ConfiguredBufferFrames;
    uint32_t               ConfiguredSilenceWord;
    uint32_t               ConfiguredRingCapFrames;
    NUDDC_ALT_CAP          ConfiguredAltCap;
} NUDDC_SHM_STATE, *PNUDDC_SHM_STATE;

/* Child PortCls WaveRT bus & stream bridge state (hot PosSnap & ProdLine live in Hot runtime) */
typedef struct _NUDDC_KS_STATE {
    /* ControlLock-protected lifetime state */
    BOOLEAN        WasapiChildEnabled; /* TRUE when Hardware Key EnableWasapiChild != 0 */
    volatile LONG  KsChildConnected;   /* 1 while nuddc_ks.sys holds active bus interface */
    BOOLEAN        StreamOpen;         /* TRUE while a WaveRT pin stream is open */
    uint32_t       StreamToken;        /* Non-zero cookie identifying active WaveRT stream */

    /* SpinLock-protected WaveRT buffer, position & notification state (single writer) */
    PMDL           WaveRtDmaMdl;       /* Dedicated DMA source MDL (KernelVa..ActualBytes) */
    PVOID          WaveRtKernelVa;     /* Page-aligned non-paged WaveRT cyclic buffer VA */
    uint32_t       BufferFrames;       /* Exact cyclic frame count */
    uint32_t       NotificationCount;  /* 0=Push, 1..8=Event-driven */
    uint32_t       PacketFrames;       /* BufferFrames / NotificationCount (0 when Push) */
    uint8_t        BufferAttached;     /* 1 while WaveRtDmaMdl/WaveRtKernelVa are valid */
    uint8_t        BufferIsContiguous; /* 1 if allocated via MmAllocateContiguousNodeMemory */
    uint8_t        BufferIsBelow4GB;   /* 1 if physically allocated < 4 GB */
    uint8_t        BufferNo64kSplit;   /* 1 if <=64KB buffer guaranteed inside single 64KB boundary */
    uint16_t       ResetEpoch;         /* Epoch bumped ONLY on Open/Attach/Detach/STOP(Reset)/Close */
    uint8_t        FrameStrideBytes;   /* 4 (16-bit), 6 (24-bit packed), or 8 (32-bit Zero-Copy) */
    uint8_t        StreamFaulted;      /* 1 while WASAPI stream latched an async error (KA-2 M-2) */

    uint64_t       CompletedFrames;       /* Cumulative DMA-completed frames since STOP */
    uint64_t       CompletedPackets;      /* Cumulative full WaveRT packets completed since STOP */
    uint64_t       LastCompletedQpcTicks; /* QPC timestamp paired with CompletedFrames */
    uint32_t       SubmitRingCursorFrames;/* Incremental SubmittedFrameIndex % BufferFrames (0 DIV) */
    uint32_t       PlayRingCursorFrames;  /* Incremental CompletedFrames % BufferFrames (0 DIV) */
    uint32_t       PacketFrameAccum;      /* Incremental CompletedFrames % PacketFrames (0 DIV) */
    uint32_t       ReservedCursor;

    PKEVENT        NotifyEvents[NUDDC_KS_MAX_NOTIFY_EVENTS];
    uint32_t       NotifyEventCount;
} NUDDC_KS_STATE, *PNUDDC_KS_STATE;

/* Isochronous streaming engine state (resides inside page-aligned NUDDC_HOT_RUNTIME) */
typedef struct _NUDDC_STREAM_ENGINE {
    /* --- CL0..CL4 (0..311): ActiveTuning (88B) + Pacing (224B), preserved across START --- */
    NUDDC_TUNING_PARAMS ActiveTuning;
    NUDDC_PACING_STATE  Pacing;

    /* --- CL4 tail + CL5 front (312..351): Hot-mutated fields preserved across START --- */
    uint64_t            SubmittedFrameIndex;     /* 312..319: Monotonic frame frontier submitted to USB */
    uint64_t            SafeReadFrameIndex;      /* 320..327: Monotonic DMA-safe reclaim frontier */
    uint64_t            LastNotifiedWriteIdx;    /* 328..335: Dekker deduplication: last notified WriteIdx */
    uint64_t            PresentedFrames;         /* 336..343: Kernel-private monotonic ASIO frames presented */
    uint32_t            TimingSeq;               /* 344..347: Kernel-private seqlock counter (even at rest) */
    uint8_t             LastOutEndedWithSilence; /* 348:      1 when last submitted OUT URB ended with silence */
    uint8_t             ShmUrbMetaDirty;         /* 349:      1 when SHM Consumer ActiveUrbMs/Q/Gen need sync */
    uint8_t             ReservedHotCrossPad[2];  /* 350..351: Explicit 8B alignment padding */

    /*
     * --- Hot per-session reset block (TotalFramesSent..PrerollFramesRemaining: 352..475 = 124B) ---
     * Zeroed in one RtlZeroMemory call on START (34 session fields total):
     *   - CL5 tail + CL6 front (352..413): steady-state hot-mutated session variables
     *   - CL6 tail             (414..447): steady-state RO / rare-write session flags & error counters
     *   - CL7 front            (448..475): CopyFallback + STOP-only post-roll fade (0 steady writes)
     */
    uint64_t            TotalFramesSent;         /* 352..359 */
    uint64_t            TotalPacketsSent;        /* 360..367 */
    uint64_t            ZeroCopyUrbCount;        /* 368..375 */
    uint64_t            DpcCount;                /* 376..383 (end of CL5) */
    uint32_t            LastNotifiedThreshold;   /* 384..387 (start of CL6): Dekker dedup threshold */
    uint32_t            NextOutStartFrame;       /* 388..391 */
    uint32_t            NextFbStartFrame;        /* 392..395 */
    uint32_t            ConsecutiveBadStartFrames;/* 396..399 */
    uint32_t            ConsecutiveOutErrors;    /* 400..403 */
    uint32_t            ConsecutiveFbErrors;     /* 404..407 */
    uint32_t            LastUsbdStatus;          /* 408..411 */
    uint8_t             FbSparseActive;          /* 412: 1 while Sparse 1-pkt FB IN is actively armed */
    uint8_t             FbSparseConsecZeroLen;   /* 413: Consecutive pktLen==0 count in Sparse FB mode */

    /* Steady-state RO / rare-write session flags & error counters (CL6 tail: 414..447) */
    uint8_t             ExplicitFrameSeeded;     /* 414 */
    uint8_t             OutFrameEverSeeded;      /* 415: Prevents concurrent BAD_START_FRAME rewind */
    uint8_t             FbFrameSeeded;           /* 416 */
    uint8_t             HasLastDpcCpu;           /* 417 */
    uint8_t             AsioUrbRampHoldCount;    /* 418: Bounded smooth URB growth ramp grace counter */
    uint8_t             FbWindowHasValid;        /* 419: 1 if current 16ms window saw a valid 4B FB pkt */
    uint8_t             FbContigConsecEmptyWin;  /* 420: Consecutive empty 16 ms windows in Contiguous FB */
    uint8_t             DrainingPostroll;        /* 421: 1 while clean STOP/PAUSE zero-tail post-roll runs */
    uint8_t             PostrollUrbsRemaining;   /* 422: Remaining post-roll URBs to submit (16-24 ms) */
    uint8_t             EffectiveOutPoolIdx;     /* 423: CL6 steady-state RO: cached OUT poolIdx [0..4] (TA-T2-3) */
    uint32_t            ActiveOutCount;          /* 424..427 */
    uint32_t            FbWindowMsAccum;         /* 428..431: Contiguous FB 16ms deduplication accumulator */
    uint32_t            FbWindowLastValid16_16;  /* 432..435: Last valid 4B FB pkt in current 16ms window */
    uint32_t            RingUnderrunCount;       /* 436..439 */
    uint32_t            DroppedPacketCount;      /* 440..443 */
    uint32_t            BadStartFrameCount;      /* 444..447 (end of CL6) */

    /* CopyFallback & STOP-only post-roll C1 smoothstep fade state (CL7 front: 448..475) */
    uint64_t            CopyFallbackUrbCount;    /* 448..455 (start of CL7) */
    int32_t             PostrollLastL;           /* 456..459 */
    int32_t             PostrollLastR;           /* 460..463 */
    uint32_t            PostrollFadeStepQ30;     /* 464..467 */
    uint32_t            PostrollFadeUQ30;        /* 468..471 */
    uint32_t            PostrollFadeRemainingFrames; /* 472..475 */

    /* --- CL7 tail + CL8 front (476..527): Hot-read RO fields preserved across START --- */
    uint32_t            PrerollFramesRemaining;  /* 476..479: Rate-change digital-zero pre-roll frames left */
    uint32_t            PoolOutBufBytes;         /* 480..483: Allocated bytes per OUT slot fallback DmaBuf */
    uint32_t            SampleRateHz;            /* 484..487 */
    uint32_t            FormatTag;               /* 488..491 */
    uint32_t            AsioBufferFrames;        /* 492..495 */
    uint32_t            SilenceWord;             /* 496..499 */
    uint32_t            ActiveRingCapFrames;     /* 500..503: Dynamic compact ASIO ring capacity */
    uint32_t            ActiveRingMask;          /* 504..507: ActiveRingCapFrames - 1 */
    uint16_t            RequestedPrerollMs;      /* 508..509: Unclamped user/default preroll (<=500) */
    uint8_t             FbSparseFallbackLatched; /* 510: 1 if 3-way fallback latched off Sparse 1-pkt */
    uint8_t             ChainedMdlFallbackLatched;/* 511: 1 if runtime circuit-breaker tripped (end of CL7) */
    uint8_t             PpmCacheHit;             /* 512: 1 if stream seeded from per-rate ppm cache (CL8) */
    uint8_t             PoolAllocated;           /* 513 */
    uint8_t             AllOutDmaContiguous;     /* 514 */
    uint8_t             AllOutDmaBelow4GB;       /* 515 */
    uint8_t             FbDmaPageIsContiguous;   /* 516 */
    uint8_t             FbDmaBelow4GB;           /* 517 */
    uint8_t             RunningBiasActive;       /* 518 */
    uint8_t             PoolOutSlots;            /* 519: Rate/session-adaptive active OUT slot count (2..6) */
    uint8_t             PoolOutVariants;         /* 520: Rate/session-adaptive OUT URB variants (1..5) */
    uint8_t             PoolFbVariants;          /* 521: Rate-adaptive FB URB variants (1..3) */
    uint8_t             PoolMaxUrbMs;            /* 522: Max OUT URB ms supported by active pool (1..16) */
    uint8_t             PoolMaxFbUrbMs;          /* 523: Max FB URB ms supported by active pool (4..16) */
    int8_t              ActiveRateSlot;          /* 524: Cached NuddcPacingSampleRateToSlot(SampleRateHz) */
    uint8_t             EffectiveTelemFull;      /* 525: 1 when TelemetryMode==FULL or TelemetryLease>0 */
    uint8_t             PostrollUrbMs;           /* 526: R5-K2: Latched stop-fade URB ms (STOP-only) */
    uint8_t             ReservedHotRoPad;        /* 527: Alignment pad */

    /* --- Cold / synchronization / diagnostic region (64B guard prevents false sharing) --- */
    uint8_t             HotColdCacheGuard[64];
    KEVENT              AllUrbsDrainedEvent;
    PVOID               FbDmaPage;             /* Single <4GB-preferred 4KB page for FbSlots[0..1] */

    /* Cold active stream alt descriptor (used only at START / pool geometry) */
    NUDDC_ALT_CAP       ActiveAltCap;
    uint32_t            PoolFbBufBytes;        /* Allocated bytes per FB slot DmaBuf (pool reuse key) */
    uint32_t            PoolFbPktStride;       /* FB packet stride bytes (pool reuse key) */
    CCHAR               PoolOutStackSize;      /* Allocated OUT WDFREQUEST IRP stack size */
    CCHAR               PoolFbStackSize;       /* Allocated FB WDFREQUEST IRP stack size */

    uint64_t            QpcFreqHz;
    uint32_t            TelemetryLeaseCount;   /* Active WDFFILEOBJECT telemetry leases (preserved across START) */
    uint32_t            ReservedColdPad;

    /* --- Cold per-session telemetry reset block (DpcIntervalCount..end: zeroed on START) --- */
    uint64_t            DpcIntervalCount;
    uint64_t            DpcIntervalSumUs_x100;
    uint32_t            DpcLastUs;
    uint32_t            DpcMaxUs;
    uint32_t            LastDpcCpuCore;
    uint32_t            CoreMigrationCount;
} NUDDC_STREAM_ENGINE, *PNUDDC_STREAM_ENGINE;

/* Compile-time verification of C6 dirty cache-line compaction & per-session zero span [TotalFramesSent..PrerollFramesRemaining) */
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, SubmittedFrameIndex) == 312);
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, TotalFramesSent)     == 352);
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, EffectiveOutPoolIdx) == 423);
C_ASSERT(NUDDC_URB_SIZE_VARIANTS == NUDDC_OUT_URB_POOL_VARIANTS);
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, PrerollFramesRemaining) == 476);
C_ASSERT((FIELD_OFFSET(NUDDC_STREAM_ENGINE, PrerollFramesRemaining) - FIELD_OFFSET(NUDDC_STREAM_ENGINE, TotalFramesSent)) == 124);
/* Cross-START persistent fields MUST stay strictly outside [TotalFramesSent..PrerollFramesRemaining) */
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, TimingSeq)                 < FIELD_OFFSET(NUDDC_STREAM_ENGINE, TotalFramesSent));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, LastOutEndedWithSilence)   < FIELD_OFFSET(NUDDC_STREAM_ENGINE, TotalFramesSent));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, ShmUrbMetaDirty)           == 349U);
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, ShmUrbMetaDirty)           < FIELD_OFFSET(NUDDC_STREAM_ENGINE, TotalFramesSent));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, FbSparseFallbackLatched)  >= FIELD_OFFSET(NUDDC_STREAM_ENGINE, PrerollFramesRemaining));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, ChainedMdlFallbackLatched)>= FIELD_OFFSET(NUDDC_STREAM_ENGINE, PrerollFramesRemaining));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, PpmCacheHit)              >= FIELD_OFFSET(NUDDC_STREAM_ENGINE, PrerollFramesRemaining));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, PoolAllocated)            >= FIELD_OFFSET(NUDDC_STREAM_ENGINE, PrerollFramesRemaining));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, EffectiveTelemFull)       >= FIELD_OFFSET(NUDDC_STREAM_ENGINE, PrerollFramesRemaining));
/* All 34 per-session reset fields MUST stay strictly inside [TotalFramesSent..PrerollFramesRemaining) */
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, LastNotifiedThreshold)    >= FIELD_OFFSET(NUDDC_STREAM_ENGINE, TotalFramesSent));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, PostrollFadeRemainingFrames) < FIELD_OFFSET(NUDDC_STREAM_ENGINE, PrerollFramesRemaining));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, CopyFallbackUrbCount)      < FIELD_OFFSET(NUDDC_STREAM_ENGINE, PrerollFramesRemaining));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, BadStartFrameCount)        < FIELD_OFFSET(NUDDC_STREAM_ENGINE, PrerollFramesRemaining));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, FbContigConsecEmptyWin)    < FIELD_OFFSET(NUDDC_STREAM_ENGINE, PrerollFramesRemaining));
/* Hot-read active stream parameters remain ahead of HotColdCacheGuard */
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, SampleRateHz)     < FIELD_OFFSET(NUDDC_STREAM_ENGINE, HotColdCacheGuard));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, FormatTag)        < FIELD_OFFSET(NUDDC_STREAM_ENGINE, HotColdCacheGuard));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, AsioBufferFrames) < FIELD_OFFSET(NUDDC_STREAM_ENGINE, HotColdCacheGuard));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, SilenceWord)      < FIELD_OFFSET(NUDDC_STREAM_ENGINE, HotColdCacheGuard));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, ActiveRateSlot)   < FIELD_OFFSET(NUDDC_STREAM_ENGINE, HotColdCacheGuard));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, DrainingPostroll) < FIELD_OFFSET(NUDDC_STREAM_ENGINE, HotColdCacheGuard));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, LastOutEndedWithSilence) < FIELD_OFFSET(NUDDC_STREAM_ENGINE, HotColdCacheGuard));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, ActiveRingCapFrames)     < FIELD_OFFSET(NUDDC_STREAM_ENGINE, HotColdCacheGuard));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, ActiveRingMask)          < FIELD_OFFSET(NUDDC_STREAM_ENGINE, HotColdCacheGuard));
C_ASSERT(FIELD_OFFSET(NUDDC_STREAM_ENGINE, EffectiveTelemFull)      < FIELD_OFFSET(NUDDC_STREAM_ENGINE, HotColdCacheGuard));

/*
 * Single page-aligned (>= 4096 B) non-paged hot runtime allocation.
 * Guarantees true 64B hardware cache-line alignment for every hot sub-block
 * despite KMDF allocating WDFDEVICE contexts on a 16B boundary.
 */
struct NUDDC_ALIGN64 _NUDDC_HOT_RUNTIME {
    NUDDC_LOCK_LINE        LockLine;                       /* +0x000: 64B SpinLock line */
    NUDDC_DRAIN_LINE       DrainLine;                      /* +0x040: 64B TotalActiveUrbCount line */
    NUDDC_KS_POS_SNAPSHOT  PosSnap;                        /* +0x080: 64B WASAPI seqlock snapshot */
    NUDDC_KS_PRODUCER_LINE ProdLine;                       /* +0x0C0: 64B WASAPI epoch-CAS producer */
    NUDDC_ZC_LINE          ZcLine;                         /* +0x100: 64B ZcStartFrames[6] */
    NUDDC_OUT_URB_SLOT     OutSlots[NUDDC_OUT_URB_SLOTS];  /* +0x140: 6 * 192B = 1152B */
    NUDDC_FB_URB_SLOT      FbSlots[NUDDC_FB_URB_SLOTS];    /* +0x5C0: 2 * 128B = 256B */
    NUDDC_STREAM_ENGINE    Engine;                         /* +0x6C0: 64B-aligned Engine state */
};

C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, LockLine)  % 64) == 0);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, DrainLine) % 64) == 0);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, PosSnap)   % 64) == 0);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, ProdLine)  % 64) == 0);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, ZcLine)    % 64) == 0);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, OutSlots)  % 64) == 0);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, FbSlots)   % 64) == 0);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, Engine)    % 64) == 0);
/* K2-P1 P-Core C6 dirty cache-line alignment inside Hot (Engine starts at +0x6C0, Pacing at +0x718) */
C_ASSERT(FIELD_OFFSET(NUDDC_HOT_RUNTIME, Engine) == 0x6C0);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, Engine) + FIELD_OFFSET(NUDDC_STREAM_ENGINE, Pacing)) == 0x718);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, Engine) + FIELD_OFFSET(NUDDC_STREAM_ENGINE, Pacing) + FIELD_OFFSET(NUDDC_PACING_STATE, SeedVerifyThresh16_48)) == 0x740);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, Engine) + FIELD_OFFSET(NUDDC_STREAM_ENGINE, Pacing) + FIELD_OFFSET(NUDDC_PACING_STATE, FastMon_16_48)) == 0x780);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, Engine) + FIELD_OFFSET(NUDDC_STREAM_ENGINE, Pacing) + FIELD_OFFSET(NUDDC_PACING_STATE, FeedbackValidCount)) == 0x7C0);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, Engine) + FIELD_OFFSET(NUDDC_STREAM_ENGINE, Pacing) + FIELD_OFFSET(NUDDC_PACING_STATE, Rate32_32)) == 0x7E8);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, Engine) + FIELD_OFFSET(NUDDC_STREAM_ENGINE, Pacing) + FIELD_OFFSET(NUDDC_PACING_STATE, PhaseAcc32_32)) == 0x7F0);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, Engine) + FIELD_OFFSET(NUDDC_STREAM_ENGINE, SubmittedFrameIndex)) == 0x7F8);
C_ASSERT((FIELD_OFFSET(NUDDC_HOT_RUNTIME, Engine) + FIELD_OFFSET(NUDDC_STREAM_ENGINE, SafeReadFrameIndex)) == 0x800);
C_ASSERT((sizeof(NUDDC_HOT_RUNTIME) % 64) == 0);
C_ASSERT(sizeof(NUDDC_HOT_RUNTIME) <= 2496);

/* Top-level WDFDEVICE context (16B-aligned by KMDF; points to page-aligned Hot runtime) */
typedef struct _NUDDC_DEVICE_CONTEXT {
    WDFDEVICE                  Device;
    KEVENT                     ControlLock; /* Inline PASSIVE_LEVEL SynchronizationEvent serializer */
    KEVENT                     HwAbortEvent;/* NotificationEvent signaled on D0Exit/SurpriseRemoval/ReleaseHw */
    PNUDDC_HOT_RUNTIME         Hot;         /* Page-aligned (>=4096B) 64B-isolated hot runtime */

    /* USB handles (IF 2 DFU is intentionally never stored or touched) */
    WDFUSBDEVICE               UsbDevice;
    WDFUSBINTERFACE            AcInterface;    /* Interface 0 (AudioControl) */
    WDFUSBINTERFACE            AsOutInterface; /* Interface 1 (AudioStreaming OUT) */
    WDFUSBPIPE                 OutIsochPipe;   /* EP 0x01 OUT (active only in Alt > 0) */
    WDFUSBPIPE                 FbIsochPipe;    /* EP 0x81 IN  (active only in Alt > 0) */
    USBD_PIPE_HANDLE           OutPipeHandle;  /* Cached WDM handle for DPC hot path */
    WDFIOTARGET                OutIoTarget;    /* Cached I/O target for DPC hot path */
    USBD_PIPE_HANDLE           FbPipeHandle;   /* Cached WDM handle for FB DPC hot path */
    WDFIOTARGET                FbIoTarget;     /* Cached I/O target for FB DPC hot path */
    uint8_t                    CurrentAsAltSetting;

    /* Direct USBDI v1 bus interface for DISPATCH_LEVEL QueryBusTime (seed/recovery only) */
    USB_BUS_INTERFACE_USBDI_V1 BusInterface;
    BOOLEAN                    HasBusInterface;
    BOOLEAN                    ChainedMdlsSupported; /* GUID_USB_CAPABILITY_CHAINED_MDLS */

    /* Sleep-prevention power request (PowerRequestSystemRequired held only during playback) */
    PVOID                      PowerRequest;
    BOOLEAN                    SystemPowerRequestActive;

    /* Hardware presence, power, ownership & clock state */
    volatile LONG              HardwarePresent;
    volatile LONG              DeviceInD0;
    volatile LONG              StreamState;        /* NUDDC_STREAM_STATE */
    volatile LONG              ActiveStreamOwner;  /* NUDDC_STREAM_OWNER (NONE/ASIO/WASAPI) */
    uint32_t                   HardwareClockRateHz;/* Last rate locked on Clock Source 41 (0=unknown) */
    BOOLEAN                    HasEnteredD0Once;
    BOOLEAN                    NeedsClockReprogramAfterResume;
    uint8_t                    RateChangedSinceLastPlay; /* 1 when clock rate changed since last START */
    uint8_t                    InitBaselineMask;         /* bit0=CX, bit1=FU verified at PrepareHardware */
    uint64_t                   LastClockVerifiedQpc;     /* QPC tick of last successful CS_CLOCK_VALID */
    uint32_t                   LastClockVerifiedRateHz;  /* RateHz validated at LastClockVerifiedQpc */
    volatile LONG              StreamingEp0ControlCount; /* Physical EP0 transfers while RUNNING (PAGE-only) */

    /* Parsed descriptors & cached capabilities */
    USB_DEVICE_DESCRIPTOR      UsbDeviceDesc;
    NUDDC_UAC2_DESC_INFO       DescInfo;
    NUDDC_CAPS_OUT             Caps;

    /* Subsystems (cold/control fields; hot lines live in DevCtx->Hot) */
    NUDDC_SHM_STATE            Shm;
    NUDDC_KS_STATE             Ks;

    /* Cold PASSIVE_LEVEL persisted tuning state (dedups registry writes on telem toggles) */
    KEVENT                     PersistLock;
    NUDDC_PERSISTED_TUNING_V1  LastPersistedBlob;
    BOOLEAN                    HasPersistedBlob;
    /* Pre-allocated PASSIVE_LEVEL work item for async DPC ERROR power cleanup (Item 8) */
    WDFWORKITEM                ErrorCleanupWorkItem;

    /*
     * Cold tail per-rate & 2-family (44.1x / 48x) crystal ppm seed cache
     * separated by >= 64B from HardwarePresent/StreamState/ActiveStreamOwner and Ks
     * to prevent cross-core false sharing (protected by Hot->LockLine.SpinLock).
     */
    uint8_t                    PpmCacheGuard[64];
    int64_t                    CachedRate16_48[NUDDC_PACING_RATE_CACHE_SLOTS];
    int64_t                    CachedFamilyBase16_48[NUDDC_PACING_FAMILY_COUNT];
    uint8_t                    CachedRateValid[NUDDC_PACING_RATE_CACHE_SLOTS];
    uint8_t                    CachedFamilyValid[NUDDC_PACING_FAMILY_COUNT];
} NUDDC_DEVICE_CONTEXT, *PNUDDC_DEVICE_CONTEXT;

C_ASSERT(FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, CachedRate16_48) >=
         FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, HardwarePresent) + 64);
C_ASSERT(FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, CachedRate16_48) >=
         FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, StreamState) + 64);
C_ASSERT(FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, CachedRate16_48) >=
         FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, ActiveStreamOwner) + 64);
C_ASSERT(FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, CachedRate16_48) >=
         FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, Ks) + sizeof(NUDDC_KS_STATE) + 64);
/* Guarantee exact contiguous span [CachedRate16_48 .. CachedFamilyValid] for NuddcInvalidatePpmCacheLocked */
C_ASSERT(FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, CachedFamilyBase16_48) ==
         FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, CachedRate16_48) + sizeof(((PNUDDC_DEVICE_CONTEXT)0)->CachedRate16_48));
C_ASSERT(FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, CachedRateValid) ==
         FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, CachedFamilyBase16_48) + sizeof(((PNUDDC_DEVICE_CONTEXT)0)->CachedFamilyBase16_48));
C_ASSERT(FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, CachedFamilyValid) ==
         FIELD_OFFSET(NUDDC_DEVICE_CONTEXT, CachedRateValid) + sizeof(((PNUDDC_DEVICE_CONTEXT)0)->CachedRateValid));

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(NUDDC_DEVICE_CONTEXT, NuddcGetDeviceContext)

/* Per-handle WDFFILEOBJECT context for lifetime-bound TelemetryLease & cleanup fence */
typedef struct _NUDDC_FILE_CONTEXT {
    BOOLEAN HoldsTelemetryLease;
    BOOLEAN CleanedUp;
} NUDDC_FILE_CONTEXT, *PNUDDC_FILE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(NUDDC_FILE_CONTEXT, NuddcGetFileContext)

/*
 * Inline PASSIVE_LEVEL serializer embedded directly in NUDDC_DEVICE_CONTEXT.
 * Immune to WDF child-handle disposal during Hybrid surprise-removal teardown
 * while parent WDFDEVICE remains pinned via InterfaceReference.
 */
_IRQL_requires_max_(APC_LEVEL)
static __forceinline void
NuddcAcquireControlLock(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    (void)KeWaitForSingleObject(
        &DevCtx->ControlLock,
        Executive,
        KernelMode,
        FALSE,
        NULL
    );
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static __forceinline void
NuddcReleaseControlLock(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
)
{
    (void)KeSetEvent(&DevCtx->ControlLock, IO_NO_INCREMENT, FALSE);
}

/* Detect whether active WaveRT stream is packet-based (WASAPI Shared via SetWritePacket).
 * Return 2U (conservative auto-packet) when NotificationCount >= 2 before the first
 * SetWritePacket arrives so Shared STOP->RUN never risks 20 ms preroll starvation. */
static __forceinline uint8_t
NuddcKsIsPacketModeLocked(
    _In_ const NUDDC_DEVICE_CONTEXT* DevCtx
)
{
    uint64_t wstate = (uint64_t)ReadAcquire64(&DevCtx->Hot->ProdLine.WriteStatePacked);
    uint16_t wEpoch = (uint16_t)(wstate >> NUDDC_KS_WSTATE_EPOCH_SHIFT);
    if (wEpoch == DevCtx->Ks.ResetEpoch &&
        (wstate & NUDDC_KS_WSTATE_PKTMODE_BIT) != 0ULL) {
        return 1U;
    }
    return (DevCtx->Ks.NotificationCount >= 2U) ? 2U : 0U;
}

/*
 * Publish consistent 64B WASAPI PosSnap cache line for lock-free audio-thread readers.
 * Caller MUST hold DevCtx->Hot->LockLine.SpinLock (defined once in ks_bus.c .text).
 */
_IRQL_requires_(DISPATCH_LEVEL)
void
NuddcKsPublishPosSnapLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN IsRunning
);

/* TA-T1-4: 5-field dynamic PosSnap seqlock publish in .text$04wasapi1 (RUNNING steady state) */
_IRQL_requires_(DISPATCH_LEVEL)
void
NuddcKsPublishPosSnapDynamicLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);

/* Publish live ActiveTuning fields to mapped ASIO SHM Consumer header under SpinLock */
_IRQL_requires_(DISPATCH_LEVEL)
void
NuddcPublishTuningToShmLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN IncludeAsioCpu
);

/*
 * TA-T1-2: Shared non-paged PASSIVE_LEVEL async ERROR cleanup helper
 * (cold .text, 0 B PAGE, 0 B Hot-6). Caller MUST hold DevCtx->ControlLock.
 * Runs idempotent teardown (MarkErrorState=TRUE) if StreamState==ERROR still holds resources,
 * then returns TRUE iff HardwarePresent != 0 && (!RequireD0 || DeviceInD0 != 0) after teardown.
 */
_IRQL_requires_(PASSIVE_LEVEL)
BOOLEAN
NuddcCleanupAsyncErrorIfStaleLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN RequireD0
);

/*
 * KA-2 shared non-paged residual ERROR clear helper (0 B PAGE, 0 B Hot-6).
 * Caller MUST hold DevCtx->ControlLock (valid at PASSIVE_LEVEL or under SpinLock).
 */
_IRQL_requires_max_(DISPATCH_LEVEL)
VOID
NuddcClearResidualErrorIfIdle(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN IncludeAsioShm
);

/* Driver & PnP callbacks */
DRIVER_INITIALIZE                     DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD             NuddcEvtDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_DESTROY        NuddcEvtDeviceContextDestroy;
EVT_WDF_DEVICE_PREPARE_HARDWARE       NuddcEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE       NuddcEvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY               NuddcEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT                NuddcEvtDeviceD0Exit;
EVT_WDF_DEVICE_SURPRISE_REMOVAL       NuddcEvtDeviceSurpriseRemoval;
EVT_WDF_FILE_CLEANUP                  NuddcEvtFileCleanup;
EVT_WDF_IO_IN_CALLER_CONTEXT          NuddcEvtIoInCallerContext;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL    NuddcEvtIoDeviceControl;
EVT_WDF_WORKITEM                      NuddcEvtErrorCleanupWorkItem;
