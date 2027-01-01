/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * nuddc_abi.h - Single Source of Truth ABI shared between:
 *   - nuddc_drv.sys (KMDF 1.31 x64 kernel driver)
 *   - nuddc_asio64.dll / nuddc_asio32.dll (ASIO 2.2 COM DLL, x64 & WoW64 x86)
 *   - nuddc-ctl.exe (Live tuning & telemetry CLI)
 *   - tests/ (User-mode unit tests)
 *
 * Binary layout is strictly identical between x86 and x64 (no pointers,
 * fixed-width integers, explicit padding, compile-time size & offset checks).
 * Target hardware: WATERFALL NU-DDC (XMOS XU208, VID_20B1 & PID_3066).
 */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#include <guiddef.h>
typedef unsigned __int8  uint8_t;
typedef unsigned __int16 uint16_t;
typedef unsigned __int32 uint32_t;
typedef unsigned __int64 uint64_t;
typedef __int8           int8_t;
typedef __int16          int16_t;
typedef __int32          int32_t;
typedef __int64          int64_t;
#define NUDDC_ALIGN64 __declspec(align(64))
#define NUDDC_STATIC_ASSERT(cond, msg) C_ASSERT(cond)
#define NUDDC_OFFSET_OF(type, field) FIELD_OFFSET(type, field)
#else
#ifndef _WINDOWS_
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <winioctl.h>
#include <guiddef.h>
#include <stddef.h>
#include <stdint.h>
#define NUDDC_ALIGN64 __declspec(align(64))
#ifdef __cplusplus
#define NUDDC_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(_MSC_VER)
#define NUDDC_STATIC_ASSERT(cond, msg) C_ASSERT(cond)
#else
#define NUDDC_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif
#define NUDDC_OFFSET_OF(type, field) offsetof(type, field)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Device Interface GUID & COM CLSID constants
 * Include <initguid.h> before nuddc_abi.h in one translation unit to define
 * GUID_DEVINTERFACE_NUDDC, or initialize a local GUID with
 * NUDDC_DEVINTERFACE_GUID_INIT.
 * ========================================================================= */

/* Device Interface GUID: {6E3D7A41-9B12-4F8C-A310-20B130660001} */
DEFINE_GUID(GUID_DEVINTERFACE_NUDDC,
    0x6e3d7a41, 0x9b12, 0x4f8c, 0xa3, 0x10, 0x20, 0xb1, 0x30, 0x66, 0x00, 0x01);

#define NUDDC_DEVINTERFACE_GUID_INIT \
    { 0x6e3d7a41UL, 0x9b12U, 0x4f8cU, { 0xa3U, 0x10U, 0x20U, 0xb1U, 0x30U, 0x66U, 0x00U, 0x01U } }

#define NUDDC_DEVINTERFACE_GUID_STR L"{6E3D7A41-9B12-4F8C-A310-20B130660001}"
#define NUDDC_ASIO_CLSID_STR        L"{6E3D7A41-9B12-4F8C-A310-20B130660012}"

/* =========================================================================
 * Core ABI & Shared Memory Ring Constants
 * ========================================================================= */

#define NUDDC_ABI_MAGIC            0x4344554EU /* 'NUDC' */
#define NUDDC_ABI_VERSION          0x00010000U /* v1.0 */
#define NUDDC_SHM_HEADER_BYTES     4096U       /* Page 0 */
#define NUDDC_RING_CAPACITY_FRAMES 65536U      /* 2^16 frames (384kHz: 170.7ms, 44.1kHz: 1486ms) */
#define NUDDC_RING_MASK            (NUDDC_RING_CAPACITY_FRAMES - 1U)
#define NUDDC_FRAME_STRIDE_BYTES   8U          /* 2ch * 32bit = 8 bytes/frame (Alt 1 PCM & Alt 2 DSD) */
#define NUDDC_RING_DATA_BYTES      (NUDDC_RING_CAPACITY_FRAMES * NUDDC_FRAME_STRIDE_BYTES) /* 524,288 B */
#define NUDDC_SHM_TOTAL_BYTES      (NUDDC_SHM_HEADER_BYTES + NUDDC_RING_DATA_BYTES)        /* 528,384 B (129 pages) */

#define NUDDC_CHANNELS             2U
#define NUDDC_SILENCE_WORD_PCM     0x00000000U
#define NUDDC_SILENCE_WORD_DSD     0x69696969U

#define NUDDC_CPU_UNCHANGED        0xFFFFFFFFU
#define NUDDC_DEFAULT_ASIO_CPU     NUDDC_CPU_UNCHANGED /* Public default: auto (OS scheduler) */
#define NUDDC_MAX_ALT_CAPS         8U

/* ASIO buffer size limits */
#define NUDDC_ASIO_MIN_BUFFER_FRAMES   64U
#define NUDDC_ASIO_MAX_BUFFER_FRAMES   8192U
#define NUDDC_ASIO_BUFFER_GRANULARITY  8U
#define NUDDC_PREF_BUF_AUTO            0U
#define NUDDC_PREF_BUF_HARMONIC        1U
#define NUDDC_PREF_BUF_HARMONIC_LONG   2U

/* Tuning bounds */
#define NUDDC_MIN_URB_MS                 1U
#define NUDDC_MAX_URB_MS                 16U /* Supports 1, 2, 4, 8, 16 ms OUT URBs */
#define NUDDC_MIN_QUEUE_COUNT            2U
#define NUDDC_MAX_QUEUE_COUNT            6U
#define NUDDC_MIN_CAPTURE_FRAMES         1U
#define NUDDC_MAX_CAPTURE_FRAMES         16U
#define NUDDC_DEFAULT_CAPTURE_FRAMES     4U
#define NUDDC_MIN_IIR_SHIFT_K            0U
#define NUDDC_MAX_IIR_SHIFT_K            7U
#define NUDDC_MIN_START_MARGIN           2U
#define NUDDC_MAX_START_MARGIN           16U
#define NUDDC_DEFAULT_START_MARGIN       6U
#define NUDDC_FB_URB_MS_AUTO             0U
#define NUDDC_MIN_FB_URB_MS              4U
#define NUDDC_MAX_FB_URB_MS              16U
#define NUDDC_MAX_PREROLL_MS             500U
#define NUDDC_DEFAULT_PREROLL_MS         40U
#define NUDDC_MAX_WASAPI_EXCL_PREROLL_MS 200U

/* Supported sample rate bitmask (NUDDC_CAPS_OUT.SupportedRatesMask) */
#define NUDDC_RATE_BIT_44100         (1U << 0)
#define NUDDC_RATE_BIT_48000         (1U << 1)
#define NUDDC_RATE_BIT_88200         (1U << 2)
#define NUDDC_RATE_BIT_96000         (1U << 3)
#define NUDDC_RATE_BIT_176400        (1U << 4)
#define NUDDC_RATE_BIT_192000        (1U << 5)
#define NUDDC_RATE_BIT_352800        (1U << 6)
#define NUDDC_RATE_BIT_384000        (1U << 7)
#define NUDDC_RATE_BIT_705600        (1U << 8)  /* [v2 reserved] */
#define NUDDC_RATE_BIT_768000        (1U << 9)  /* [v2 reserved] */
#define NUDDC_RATE_MASK_V1_ALL       0x000000FFU

/* NUDDC_CAPS_OUT.FeaturesFlags */
#define NUDDC_FEAT_V1_PCM_384K_MAX        (1U << 0)
#define NUDDC_FEAT_DSD_RAW_ALT_DETECTED   (1U << 1)
#define NUDDC_FEAT_WASAPI_CHILD_ENABLED   (1U << 2) /* Hybrid edition: EnableWasapiChild != 0 */
#define NUDDC_FEAT_WASAPI_KS_CONNECTED    (1U << 3) /* Child nuddc_ks.sys queried bus interface */
#define NUDDC_FEAT_CHAINED_MDLS_SUPPORTED (1U << 4) /* xHCI controller supports Chained Partial-MDLs */

/* NUDDC_CAPS_OUT.FuInitNormalized */
#define NUDDC_FU_NORM_UNMUTED           (1U << 0)
#define NUDDC_FU_NORM_VOL_RESET_0DB     (1U << 1)
#define NUDDC_FU_NORM_VERIFIED_OK       (1U << 2)

/* NUDDC_SHM_PRODUCER.ProducerFlags */
#define NUDDC_PROD_FLAG_PRIMED          (1U << 0)
#define NUDDC_PROD_FLAG_MUTE_REQUEST    (1U << 1)
#define NUDDC_PROD_FLAG_WAITING         (1U << 2) /* Dekker wakeup: producer sleeping on NotifyEvent */
#define NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE (1U << 3) /* Opt-in dedicated-core NO-MMCSS mode actively running */

/* NUDDC_TUNING_PARAMS.ClampedFlags */
#define NUDDC_CLAMP_URB_MS              (1U << 0)
#define NUDDC_CLAMP_QUEUE_COUNT         (1U << 1)
#define NUDDC_CLAMP_IIR_SHIFT_K         (1U << 2)
#define NUDDC_CLAMP_CAPTURE_FRAMES      (1U << 3)
#define NUDDC_CLAMP_START_MARGIN        (1U << 4)
#define NUDDC_CLAMP_EP0_POLL_MS         (1U << 5)
#define NUDDC_CLAMP_FB_URB_MS           (1U << 6)
#define NUDDC_CLAMP_WAVERT_BUFFER       (1U << 7) /* Clamped to fit active WaveRT period */
#define NUDDC_CLAMP_PREROLL_MS          (1U << 8) /* RateChangePrerollMs clamped (max or WASAPI safety) */
#define NUDDC_CLAMP_PACING_MODE         (1U << 9) /* InfraBlk16 fell back to Delta-Sigma (<16 ms URB) */
#define NUDDC_CLAMP_ZERO_COPY           (1U << 10)/* ZeroCopy fell back to Copy (non-32-bit packed PCM) */

/* NUDDC_TUNING_PARAMS.ExtFlags (low byte: request bits; high byte: live driver status) */
#define NUDDC_EXT_REQ_MASK                  0x00FFU
#define NUDDC_EXT_REQ_FB_SPARSE_1PKT        (1U << 0) /* Sparse 1-pkt 16ms Explicit-StartFrame FB IN coalesced to OUT end */
#define NUDDC_EXT_REQ_CHAINED_MDL           (1U << 1) /* Chained Partial-MDL wraparound for 100% Zero-Copy */
#define NUDDC_EXT_REQ_PPM_CACHE             (1U << 2) /* Per-rate converged crystal ppm seed cache */
#define NUDDC_EXT_REQ_PREROLL_EXPLICIT      (1U << 3) /* Transient flag: caller explicitly set RateChangePrerollMs (cleared by driver) */
/* Bits 4..5 reserved (0) */
#define NUDDC_EXT_REQ_BATCH_SHIFT           6U        /* Bits 6..7: ASIO Batch Refill Hysteresis (0=1x default, 1=2x, 2=4x, 3=8x) */
#define NUDDC_EXT_REQ_BATCH_MASK            0x00C0U
#define NUDDC_EXT_REQ_DEFAULT_MASK          (NUDDC_EXT_REQ_FB_SPARSE_1PKT | NUDDC_EXT_REQ_CHAINED_MDL | NUDDC_EXT_REQ_PPM_CACHE)
#define NUDDC_EXT_REQ_LIVE_MASK             (NUDDC_EXT_REQ_DEFAULT_MASK | NUDDC_EXT_REQ_BATCH_MASK)
#define NUDDC_EXT_REQ_PERSIST_MASK          (NUDDC_EXT_REQ_DEFAULT_MASK | NUDDC_EXT_REQ_BATCH_MASK)

#define NUDDC_ASIO_BATCH_1X                 0U
#define NUDDC_ASIO_BATCH_2X                 1U
#define NUDDC_ASIO_BATCH_4X                 2U
#define NUDDC_ASIO_BATCH_8X                 3U
#define NUDDC_ASIO_BATCH_CODE_TO_MULT(code) (1U << (((uint32_t)(code)) & 3U))

#define NUDDC_EXT_GET_BATCH_CODE(extFlags)  ((((uint32_t)(extFlags)) & NUDDC_EXT_REQ_BATCH_MASK) >> NUDDC_EXT_REQ_BATCH_SHIFT)
#define NUDDC_EXT_SET_BATCH_CODE(extFlags, code) \
    ((uint16_t)((((uint32_t)(extFlags)) & ~NUDDC_EXT_REQ_BATCH_MASK) | \
                ((((uint32_t)(code)) << NUDDC_EXT_REQ_BATCH_SHIFT) & NUDDC_EXT_REQ_BATCH_MASK)))

/* Packed NUDDC_SHM_CONSUMER.RequestedSimdMode layout (100% backward-compatible when batch==0):
 *   bits  0.. 7 : AsioSimdMode  (NUDDC_SIMD_MODE: 0..4)
 *   bits  8.. 9 : Reserved (0)
 *   bits 10..11 : AsioBatchCode (0=1x, 1=2x, 2=4x, 3=8x)
 */
#define NUDDC_SHM_ASIO_SIMD_MASK            0x000000FFU
#define NUDDC_SHM_ASIO_BATCH_SHIFT          10U
#define NUDDC_SHM_ASIO_BATCH_MASK           0x00000C00U

#define NUDDC_SHM_PACK_ASIO_MODE(simdMode, batchCode) \
    ((((uint32_t)(simdMode)) & NUDDC_SHM_ASIO_SIMD_MASK) | \
     ((((uint32_t)(batchCode)) << NUDDC_SHM_ASIO_BATCH_SHIFT) & NUDDC_SHM_ASIO_BATCH_MASK))
#define NUDDC_SHM_UNPACK_SIMD_MODE(packed)  (((uint32_t)(packed)) & NUDDC_SHM_ASIO_SIMD_MASK)
#define NUDDC_SHM_UNPACK_BATCH_CODE(packed) ((((uint32_t)(packed)) & NUDDC_SHM_ASIO_BATCH_MASK) >> NUDDC_SHM_ASIO_BATCH_SHIFT)

#define NUDDC_EXT_STAT_MASK                 0xFF00U   /* Driver-populated read-only live status bits */
#define NUDDC_EXT_STAT_FB_SPARSE_ACTIVE     (1U << 8)
#define NUDDC_EXT_STAT_FB_SPARSE_FALLBACK   (1U << 9)
#define NUDDC_EXT_STAT_CHAINED_MDL_ACTIVE   (1U << 10)
#define NUDDC_EXT_STAT_CHAINED_MDL_FALLBACK (1U << 11)
#define NUDDC_EXT_STAT_PPM_CACHE_HIT        (1U << 12)
#define NUDDC_EXT_STAT_CRYSTAL_LOCKED       (1U << 13) /* Real kernel 2-stage Crystal Lock state (RUNNING only) */
#define NUDDC_EXT_STAT_TYPE2_ACTIVE         (1U << 14) /* Real kernel Type-2 integral loop active (RUNNING only) */
#define NUDDC_EXT_STAT_TELEM_LEASE_ACTIVE   (1U << 15) /* One or more FileObject telemetry leases currently held */

/* NUDDC_STATS_OUT.ContiguousDmaFlags */
#define NUDDC_DMA_FLAG_SHM_CONTIGUOUS       (1U << 0) /* SharedRing allocated via MmAllocateContiguousNodeMemory */
#define NUDDC_DMA_FLAG_OUT_CONTIGUOUS       (1U << 1) /* All OUT fallback DmaBufs allocated contiguously */
#define NUDDC_DMA_FLAG_WASAPI_CONTIGUOUS    (1U << 2) /* WaveRT cyclic buffer allocated contiguously */
#define NUDDC_DMA_FLAG_SHM_BELOW_4GB        (1U << 3) /* SharedRing physically allocated < 4 GB (32-bit xHCI DMA safe) */
#define NUDDC_DMA_FLAG_OUT_BELOW_4GB        (1U << 4) /* All OUT fallback DmaBufs physically allocated < 4 GB */
#define NUDDC_DMA_FLAG_WASAPI_BELOW_4GB     (1U << 5) /* WaveRT cyclic buffer physically allocated < 4 GB */
#define NUDDC_DMA_FLAG_FB_BELOW_4GB         (1U << 6) /* Feedback IN DmaBuf page physically allocated < 4 GB */
#define NUDDC_DMA_FLAG_WASAPI_NO_64K_SPLIT  (1U << 7) /* <=64KB WaveRT buffer guaranteed inside single 64KB boundary */

/* NUDDC_STATS_IN.Flags */
#define NUDDC_STATS_FLAG_RESET          (1U << 0)

/* =========================================================================
 * IOCTL Codes (METHOD_BUFFERED throughout)
 * ========================================================================= */

#define FILE_DEVICE_NUDDC          0x8000U
#define IOCTL_NUDDC_GET_CAPS        CTL_CODE(FILE_DEVICE_NUDDC, 0x800, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_NUDDC_OPEN_STREAM     CTL_CODE(FILE_DEVICE_NUDDC, 0x801, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_NUDDC_SET_FORMAT      CTL_CODE(FILE_DEVICE_NUDDC, 0x802, METHOD_BUFFERED, FILE_WRITE_DATA)
#define IOCTL_NUDDC_START           CTL_CODE(FILE_DEVICE_NUDDC, 0x803, METHOD_BUFFERED, FILE_WRITE_DATA)
#define IOCTL_NUDDC_STOP            CTL_CODE(FILE_DEVICE_NUDDC, 0x804, METHOD_BUFFERED, FILE_WRITE_DATA)
#define IOCTL_NUDDC_SET_TUNING_LIVE   CTL_CODE(FILE_DEVICE_NUDDC, 0x805, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_NUDDC_GET_STATS           CTL_CODE(FILE_DEVICE_NUDDC, 0x806, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_NUDDC_SET_TELEMETRY_LEASE CTL_CODE(FILE_DEVICE_NUDDC, 0x807, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_NUDDC_GET_ASIO_INFO       CTL_CODE(FILE_DEVICE_NUDDC, 0x808, METHOD_BUFFERED, FILE_READ_DATA)

/* =========================================================================
 * Enumerations
 * ========================================================================= */

typedef enum _NUDDC_FORMAT_TAG {
    NUDDC_FMT_NONE       = 0,
    NUDDC_FMT_PCM_S32LE  = 1, /* IF 1 Alt 1: 32-bit signed LE interleaved (8 B/frame) */
    NUDDC_FMT_DSD_U32_BE = 2, /* [v2 reserved] IF 1 Alt 2: Native DSD 32-bit BE (XMOS RAW_DATA) */
    NUDDC_FMT_DSD_U32_LE = 3  /* [v2 reserved] IF 1 Alt 2: Native DSD 32-bit LE */
} NUDDC_FORMAT_TAG;

typedef enum _NUDDC_STREAM_STATE {
    NUDDC_STATE_CLOSED    = 0,
    NUDDC_STATE_OPENED    = 1,
    NUDDC_STATE_READY     = 2, /* Format configured & Alt selected */
    NUDDC_STATE_RUNNING   = 3,
    NUDDC_STATE_STOPPING  = 4,
    NUDDC_STATE_ERROR     = 5,
    NUDDC_STATE_SUSPENDED = 6  /* S3/D3 power suspend drain complete; awaiting D0Entry resume */
} NUDDC_STREAM_STATE;

typedef enum _NUDDC_STREAM_OWNER {
    NUDDC_OWNER_NONE   = 0,
    NUDDC_OWNER_ASIO   = 1,
    NUDDC_OWNER_WASAPI = 2
} NUDDC_STREAM_OWNER;

typedef enum _NUDDC_PACING_MODE {
    NUDDC_PACING_DELTA_SIGMA_1ST = 0, /* 1st-order Delta-Sigma phase accumulator (+/-1 sample) */
    NUDDC_PACING_SIMPLE_CHUNK    = 1, /* Uniform base + end-of-URB remainder (live comparison) */
    NUDDC_PACING_INFRA_BLK16     = 2  /* Centered single-plateau 128-pkt 16 ms URB (0 mul/div; <128 -> DS1) */
} NUDDC_PACING_MODE;

typedef enum _NUDDC_START_MODE {
    NUDDC_START_EXPLICIT_FRAME = 0, /* GetCurrentFrameNumber + Margin, then += UrbMs */
    NUDDC_START_ASAP           = 1  /* USBD_START_ISO_TRANSFER_ASAP (live comparison / fallback) */
} NUDDC_START_MODE;

typedef enum _NUDDC_FB_FILTER_MODE {
    NUDDC_FB_FILTER_LEGACY_1ST  = 0, /* 1st-order symmetric-rounded IIR (live comparison) */
    NUDDC_FB_FILTER_ULTRAPURE_2 = 1  /* Q16.48 Hampel 3-pt gate + 2nd-order critically damped IIR */
} NUDDC_FB_FILTER_MODE;

typedef enum _NUDDC_SIMD_MODE {
    NUDDC_SIMD_SSE2      = 0, /* 128-bit SSE2 temporal (avoids 256-bit AVX2 lane wakeup) */
    NUDDC_SIMD_AVX2      = 1, /* 256-bit AVX2 temporal (live comparison) */
    NUDDC_SIMD_SSE2_NT   = 2, /* 128-bit SSE2 non-temporal MOVNTDQ + SFENCE (default: zero L2 snoop) */
    NUDDC_SIMD_NOSIMD    = 3, /* 0-SIMD pure integer GPR interleave (0 XMM/YMM/ZMM, 0 CRT memcpy/memset) */
    NUDDC_SIMD_NOSIMD_NT = 4  /* 0-SIMD pure integer GPR non-temporal MOVNTI + SFENCE (0 XMM/YMM/ZMM) */
} NUDDC_SIMD_MODE;

typedef enum _NUDDC_TELEMETRY_MODE {
    NUDDC_TELEM_SILENT = 0, /* Default: skip 2nd QPC, DIV, LiveTelem writes during playback */
    NUDDC_TELEM_FULL   = 1  /* Full DPC timing & LiveTelem updates (stats/diag mode) */
} NUDDC_TELEMETRY_MODE;

/* =========================================================================
 * Shared Memory Page 0 Layout (64B Cache-Line Isolated, Zero False Sharing)
 * ========================================================================= */

/* Cache Line 0 (0x000..0x03F): Immutable/format metadata written by kernel */
typedef struct NUDDC_ALIGN64 _NUDDC_SHM_META {
    uint32_t Magic;                /* NUDDC_ABI_MAGIC */
    uint32_t AbiVersion;           /* NUDDC_ABI_VERSION */
    uint32_t RingCapacityFrames;   /* 65536 (power of 2) */
    uint32_t RingMask;             /* RingCapacityFrames - 1 */
    uint32_t FrameStrideBytes;     /* 8 */
    uint32_t SampleRateHz;         /* 44100..384000 (v2: ..768000) */
    uint32_t FormatTag;            /* NUDDC_FORMAT_TAG */
    uint32_t AsioBufferFrames;     /* Requested ASIO block frames (notification threshold) */
    uint32_t SilenceWord;          /* PCM: 0x00000000, DSD: 0x69696969 */
    uint32_t Channels;             /* 2 */
    uint64_t QpcFrequencyHz;       /* KeQueryPerformanceCounter frequency */
    uint32_t Reserved[4];
} NUDDC_SHM_META;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_SHM_META) == 64, "NUDDC_SHM_META must be 64B");

/* Cache Line 1 (0x040..0x07F): Producer-owned (ASIO DLL writes, kernel DPC reads) */
typedef struct NUDDC_ALIGN64 _NUDDC_SHM_PRODUCER {
    volatile uint64_t WriteFrameIndex;    /* Monotonic frame count (Release store) */
    volatile uint64_t ProducerBlocksDone; /* ASIO bufferSwitch completions */
    volatile uint32_t ProducerFlags;      /* bit0: Primed, bit1: MuteRequest, bit2: Waiting, bit3: NoMmcssActive */
    volatile uint32_t NotifyThreshold;    /* Low-water mark (frames): wake NotifyEvent when ringFill <= threshold */
    volatile uint32_t ActiveAsioCpuIndex; /* Currently active/pinned Logical CPU of ASIO thread (0xFFFFFFFF=pending/unmapped) */
    uint32_t Reserved0;
    uint64_t Reserved[4];
} NUDDC_SHM_PRODUCER;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_SHM_PRODUCER) == 64, "NUDDC_SHM_PRODUCER must be 64B");

/* Cache Line 2 (0x080..0x0BF): Consumer-owned (kernel DPC writes, ASIO DLL reads) */
typedef struct NUDDC_ALIGN64 _NUDDC_SHM_CONSUMER {
    volatile uint64_t ReadFrameIndex;      /* DMA-safe reclaim frontier (Release store) */
    volatile uint64_t PresentedFrames;     /* Total USB frames completed (ASIO getSamplePosition) */
    volatile uint64_t LastDpcQpcTicks;     /* QPC timestamp at last OUT URB completion */
    volatile uint32_t StreamState;         /* NUDDC_STREAM_STATE */
    volatile uint32_t XrunCount;           /* Ring underrun counter */
    volatile uint32_t ActiveUrbMs;         /* Currently active URB length (ms) */
    volatile uint32_t ActiveTuningGen;     /* Tuning generation applied by DPC */
    volatile uint32_t RequestedAsioCpu;    /* Target ASIO CPU from SET_TUNING_LIVE (0xFFFFFFFF=unchanged) */
    volatile uint32_t RequestedSimdMode;   /* Packed ASIO mode: bits 0..7=SimdMode(0..4), 8..9=reserved(0), 10..11=BatchCode(0..3) */
    volatile uint64_t SubmittedFrameIndex; /* Monotonic frame count already submitted to USB */
    volatile uint32_t TimingSeq;           /* Seqlock for (ReadFrameIndex, SubmittedFrameIndex, XrunCount, PresentedFrames, LastDpcQpcTicks): odd=writing, even=stable */
    volatile uint32_t ActiveQueueCount;    /* Currently active OUT URB queue count (0 = legacy/unknown) */
} NUDDC_SHM_CONSUMER;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_SHM_CONSUMER) == 64, "NUDDC_SHM_CONSUMER must be 64B");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_SHM_CONSUMER, RequestedSimdMode) == 44, "RequestedSimdMode offset must be 44");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_SHM_CONSUMER, SubmittedFrameIndex) == 48, "SubmittedFrameIndex offset must be 48");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_SHM_CONSUMER, TimingSeq) == 56, "TimingSeq offset must be 56");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_SHM_CONSUMER, ActiveQueueCount) == 60, "ActiveQueueCount offset must be 60");

/* Cache Line 3 (0x0C0..0x0FF): Lightweight live telemetry (kernel DPC writes) */
typedef struct NUDDC_ALIGN64 _NUDDC_SHM_LIVE_TELEM {
    volatile uint32_t FbLast16_16;        /* Latest valid Feedback 16.16 raw value */
    volatile uint32_t FbInCapture;        /* 1 = capture phase, 0 = steady tracking */
    volatile uint64_t FbSmoothed32_32;    /* Current smoothed rate 32.32 */
    volatile uint32_t DpcLastUs;          /* Most recent DPC duration (us) */
    volatile uint32_t DpcMaxUs;           /* Peak DPC duration (us) */
    volatile uint32_t RingFillFrames;     /* Ring fill level at last DPC */
    volatile uint32_t DroppedPackets;     /* Cumulative error-completed packets */
    uint64_t Reserved[4];
} NUDDC_SHM_LIVE_TELEM;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_SHM_LIVE_TELEM) == 64, "NUDDC_SHM_LIVE_TELEM must be 64B");

typedef struct _NUDDC_SHM_HEADER {
    NUDDC_SHM_META       Meta;            /* 0x000..0x03F */
    NUDDC_SHM_PRODUCER   Producer;        /* 0x040..0x07F */
    NUDDC_SHM_CONSUMER   Consumer;        /* 0x080..0x0BF */
    NUDDC_SHM_LIVE_TELEM LiveTelem;       /* 0x0C0..0x0FF */
    uint8_t              PadToPage[NUDDC_SHM_HEADER_BYTES - 256];
} NUDDC_SHM_HEADER;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_SHM_HEADER) == NUDDC_SHM_HEADER_BYTES, "NUDDC_SHM_HEADER must be 4096B");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_SHM_HEADER, Meta) == 0, "Meta offset must be 0");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_SHM_HEADER, Producer) == 64, "Producer offset must be 64");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_SHM_HEADER, Consumer) == 128, "Consumer offset must be 128");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_SHM_HEADER, LiveTelem) == 192, "LiveTelem offset must be 192");

/* Pointer to interleaved 32-bit stereo ring data immediately following Page 0 */
#define NUDDC_SHM_RING_BYTES(hdrPtr) (((uint8_t*)(hdrPtr)) + NUDDC_SHM_HEADER_BYTES)
#define NUDDC_SHM_RING_FRAMES_S32(hdrPtr) ((int32_t*)NUDDC_SHM_RING_BYTES(hdrPtr))

/* =========================================================================
 * IOCTL Payload Structures (Identical x86/x64 Alignment & Padding)
 * ========================================================================= */

typedef struct _NUDDC_ALT_CAP {
    uint8_t  InterfaceNumber;   /* Real HW: 1 */
    uint8_t  AltSetting;        /* Real HW: 1 (PCM32), 2 (RAW_DATA DSD) */
    uint8_t  FormatTag;         /* NUDDC_FORMAT_TAG */
    uint8_t  SubslotSize;       /* Real HW: 4 (32-bit) */
    uint8_t  BitResolution;     /* Real HW: 32 */
    uint8_t  OutEpAddress;      /* Real HW: 0x01 */
    uint8_t  OutEpInterval;     /* Real HW: 1 (125us) */
    uint8_t  FbEpAddress;       /* Real HW: 0x81 */
    uint16_t OutMaxPacketSize;  /* Real HW: 776 (0x0308) */
    uint8_t  FbEpInterval;      /* Real HW: 4 (8 uFrames = 1ms) */
    uint8_t  LockDelayUnits;    /* Real HW: 2 (samples) */
    uint16_t FbMaxPacketSize;   /* Real HW: 4 */
    uint16_t LockDelayValue;    /* Real HW: 8 */
} NUDDC_ALT_CAP;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_ALT_CAP) == 16, "NUDDC_ALT_CAP must be 16B");

typedef struct _NUDDC_CAPS_OUT {
    uint32_t AbiVersion;
    uint16_t VendorId;           /* Real HW: 0x20B1 */
    uint16_t ProductId;          /* Real HW: 0x3066 */
    uint16_t BcdDevice;          /* Real HW: 0x0130 */
    uint8_t  AcInterfaceNumber;  /* Real HW: 0 */
    uint8_t  ClockSourceId;      /* Real HW: 41 (0x29) */
    uint8_t  ClockSelectorId;    /* Real HW: 40 (0x28) */
    uint8_t  FeatureUnitId;      /* Real HW: 10 (0x0A) */
    uint8_t  DfuInterfaceNumber; /* Real HW: 2 (untouched) */
    uint8_t  FuInitNormalized;   /* NUDDC_FU_NORM_* */
    uint32_t SupportedRatesMask; /* NUDDC_RATE_BIT_* */
    uint32_t AltCapCount;        /* Real HW: 2 (Alt 1 PCM32 + Alt 2 RAW_DATA) */
    NUDDC_ALT_CAP AltCaps[NUDDC_MAX_ALT_CAPS];
    uint32_t FeaturesFlags;      /* NUDDC_FEAT_* */
    uint32_t Reserved[2];
} NUDDC_CAPS_OUT;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_CAPS_OUT) == 164, "NUDDC_CAPS_OUT must be 164B");

typedef struct _NUDDC_OPEN_STREAM_IN {
    uint32_t AbiVersion;
    uint32_t Flags;              /* Reserved (0) */
    uint64_t NotifyEventHandle;  /* Win32 CreateEvent handle (zero-extended on x86) */
} NUDDC_OPEN_STREAM_IN;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_OPEN_STREAM_IN) == 16, "NUDDC_OPEN_STREAM_IN must be 16B");

typedef struct _NUDDC_OPEN_STREAM_OUT {
    uint64_t ShmUserVa;          /* Mapped shared memory base VA in caller process */
    uint32_t ShmTotalBytes;      /* NUDDC_SHM_TOTAL_BYTES (528384) */
    uint32_t RingOffsetBytes;    /* NUDDC_SHM_HEADER_BYTES (4096) */
    uint32_t RingCapacityFrames; /* NUDDC_RING_CAPACITY_FRAMES (65536) */
    uint32_t Reserved;
} NUDDC_OPEN_STREAM_OUT;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_OPEN_STREAM_OUT) == 24, "NUDDC_OPEN_STREAM_OUT must be 24B");

/* NUDDC_SET_FORMAT_IN.Flags */
#define NUDDC_SET_FORMAT_FLAG_COMPACT_RING  (1U << 0)

typedef struct _NUDDC_SET_FORMAT_IN {
    uint32_t SampleRateHz;       /* v1: 44100..384000 */
    uint32_t FormatTag;          /* v1: NUDDC_FMT_PCM_S32LE only */
    uint32_t AsioBufferFrames;   /* 64..8192 */
    uint32_t Flags;              /* NUDDC_SET_FORMAT_FLAG_* */
} NUDDC_SET_FORMAT_IN;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_SET_FORMAT_IN) == 16, "NUDDC_SET_FORMAT_IN must be 16B");

/* Live tuning payload (input and output for IOCTL_NUDDC_SET_TUNING_LIVE) */
typedef struct _NUDDC_TUNING_PARAMS {
    uint32_t UrbMs;                 /* Requested: 1, 2, 4, 8, 16 (352.8/384kHz auto-clamped <= 8) */
    uint32_t UrbQueueCount;         /* Requested: 2..6 (352.8/384kHz: <= 3 at 8ms, <= 4 at <=4ms) */
    uint32_t PacingMode;            /* NUDDC_PACING_MODE (0=DeltaSigma, 1=Simple, 2=InfraBlk16) */
    uint32_t FeedbackCaptureFrames; /* Capture phase valid FB count: 1..16 (default 4) */
    uint32_t FeedbackIirShiftK;     /* Steady IIR shift k: 0..7 (352.8/384k: UltraPure<=5, Legacy<=3) */
    uint32_t StartMode;             /* NUDDC_START_MODE (0=ExplicitFrame, 1=ASAP) */
    uint32_t StartMarginFrames;     /* Explicit StartFrame lead margin (ms): 2..16 (default 6) */
    uint32_t DebugEp0PollMs;        /* Reserved/legacy: always clamped to 0 (strictly zero EP0 during play) */
    uint32_t TargetAsioCpuIndex;    /* 0xFFFFFFFF=unchanged, 0..63=Live ASIO CPU pin */
    uint32_t ZeroCopyMode;          /* 0=Copy to DmaBuf, 1=True Zero-Copy Partial-MDL (default 1) */
    uint32_t FbUrbMs;               /* 0=Auto (<=384k:16ms, >=705.6k:4ms), or 4, 8, 16 */
    uint32_t FbPhaseAlign;          /* 0=ASAP, 1=Explicit StartFrame aligned with OUT (default 1) */
    uint32_t FeedbackFilterMode;    /* NUDDC_FB_FILTER_MODE (0=Legacy1st, 1=UltraPure2nd default) */
    uint32_t AsioSimdMode;          /* NUDDC_SIMD_MODE (0=SSE2, 1=AVX2, 2=SSE2_NT default, 3=NOSIMD, 4=NOSIMD_NT) */
    uint32_t TelemetryMode;         /* NUDDC_TELEMETRY_MODE (0=Silent default, 1=Full) */
    /* --- Output fields populated by driver --- */
    uint32_t EffectiveUrbMs;        /* Clamped effective OUT URB length (ms) */
    uint32_t EffectiveQueueCount;   /* Clamped effective in-flight OUT queue count */
    uint32_t EffectiveIirShiftK;    /* Clamped effective IIR shift k */
    uint32_t EffectiveFbUrbMs;      /* Resolved/clamped effective FB URB length (4, 8, or 16 ms) */
    uint32_t ClampedFlags;          /* NUDDC_CLAMP_* */
    uint32_t TuningGeneration;      /* Monotonic update generation counter */
    uint16_t RateChangePrerollMs;   /* 0=Off or 1..500ms digital-zero pre-roll on rate-change only */
    uint16_t ExtFlags;              /* Low byte: request bits (NUDDC_EXT_REQ_*); High byte: live driver status (NUDDC_EXT_STAT_*) */
} NUDDC_TUNING_PARAMS;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_TUNING_PARAMS) == 88, "NUDDC_TUNING_PARAMS must be 88B");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_TUNING_PARAMS, ZeroCopyMode) == 36, "ZeroCopyMode offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_TUNING_PARAMS, EffectiveUrbMs) == 60, "EffectiveUrbMs offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_TUNING_PARAMS, EffectiveFbUrbMs) == 72, "EffectiveFbUrbMs offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_TUNING_PARAMS, RateChangePrerollMs) == 84, "RateChangePrerollMs offset must be 84");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_TUNING_PARAMS, ExtFlags) == 86, "ExtFlags offset must be 86");

typedef struct _NUDDC_STATS_IN {
    uint32_t Flags; /* bit0: NUDDC_STATS_FLAG_RESET */
} NUDDC_STATS_IN;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_STATS_IN) == 4, "NUDDC_STATS_IN must be 4B");

typedef struct _NUDDC_TELEMETRY_LEASE_IN {
    uint32_t Enable; /* 0 = release FileObject telemetry lease, non-zero = acquire lease */
} NUDDC_TELEMETRY_LEASE_IN;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_TELEMETRY_LEASE_IN) == 4, "NUDDC_TELEMETRY_LEASE_IN must be 4B");

/* NUDDC_ASIO_INFO_OUT.Flags (additive PAGE-only IOCTL_NUDDC_GET_ASIO_INFO = 0x808) */
#define NUDDC_ASIO_INFO_FLAG_SHM_MAPPED      (1U << 0) /* An ASIO host currently holds an open SHM stream */
#define NUDDC_ASIO_INFO_FLAG_FORMAT_READY    (1U << 1) /* ASIO format has been configured */
#define NUDDC_ASIO_INFO_FLAG_ACTIVE_OWNER    (1U << 2) /* ASIO currently owns the streaming engine */
#define NUDDC_ASIO_INFO_FLAG_PRIMED          (1U << 3) /* SHM Producer.ProducerFlags & PRIMED */
#define NUDDC_ASIO_INFO_FLAG_WAITING         (1U << 4) /* SHM Producer.ProducerFlags & WAITING */
#define NUDDC_ASIO_INFO_FLAG_NO_MMCSS_ACTIVE (1U << 5) /* SHM Producer.ProducerFlags & NO_MMCSS_ACTIVE */

typedef struct _NUDDC_ASIO_INFO_OUT {
    uint32_t Flags;                 /*  0.. 3: NUDDC_ASIO_INFO_FLAG_* */
    uint32_t ActiveAsioCpuIndex;    /*  4.. 7: Live SHM Producer.ActiveAsioCpuIndex (0xFFFFFFFF if unmapped) */
    uint32_t RequestedAsioCpu;      /*  8..11: Current target ASIO CPU (0xFFFFFFFF=auto) */
    uint32_t AsioBufferFrames;      /* 12..15: Active ASIO buffer frames from SHM Meta (0 if unmapped) */
    uint32_t RingCapacityFrames;    /* 16..19: Active compact ring capacity from SHM Meta (0 if unmapped) */
    uint32_t SampleRateHz;          /* 20..23: Active ASIO sample rate from SHM Meta (0 if unmapped) */
    uint32_t NotifyThresholdFrames; /* 24..27: Live SHM Producer.NotifyThreshold */
    uint32_t EffectiveUrbMs;        /* 28..31: Active OUT URB ms while ASIO RUNNING (0 if idle) */
    uint32_t EffectiveQueueCount;   /* 32..35: Active OUT URB queue count while ASIO RUNNING (0 if idle) */
    uint32_t RequestedSimdMode;     /* 36..39: Live packed RequestedSimdMode (SIMD + BatchCode) */
    uint64_t ProducerBlocksDone;    /* 40..47: Live SHM Producer.ProducerBlocksDone */
} NUDDC_ASIO_INFO_OUT;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_ASIO_INFO_OUT) == 48, "NUDDC_ASIO_INFO_OUT must be 48B");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_ASIO_INFO_OUT, ActiveAsioCpuIndex) == 4, "ActiveAsioCpuIndex offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_ASIO_INFO_OUT, AsioBufferFrames) == 12, "AsioBufferFrames offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_ASIO_INFO_OUT, RingCapacityFrames) == 16, "RingCapacityFrames offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_ASIO_INFO_OUT, ProducerBlocksDone) == 40, "ProducerBlocksDone offset");

typedef struct _NUDDC_STATS_OUT {
    uint32_t StreamState;
    uint32_t SampleRateHz;
    uint32_t FormatTag;
    uint32_t StreamOwner;            /* NUDDC_STREAM_OWNER (0=NONE, 1=ASIO, 2=WASAPI) */
    /* XRUN / Error stats */
    uint64_t TotalFramesSent;
    uint64_t TotalPacketsSent;
    uint32_t RingUnderrunCount;
    uint32_t DroppedPacketCount;
    uint32_t BadStartFrameCount;
    uint32_t LastUsbdStatus;
    /* Feedback stats (16.16 / 32.32) */
    uint64_t FeedbackValidCount;
    uint32_t FeedbackInvalidCount;
    uint32_t FeedbackOutlierCount;
    uint32_t FbMin16_16;
    uint32_t FbMax16_16;
    uint32_t FbLast16_16;
    uint32_t FbJitterMaxDelta16_16; /* Max |fb[n] - fb[n-1]| across consecutive valid samples */
    uint64_t FbSmoothed32_32;
    /* DPC performance stats */
    uint64_t DpcCount;
    uint32_t DpcLastUs;
    uint32_t DpcMaxUs;
    uint32_t DpcAvgUs_x100;         /* 0.01us resolution interval average */
    uint32_t LastDpcCpuCore;        /* Logical CPU core that ran the last xHCI DPC */
    uint32_t CoreMigrationCount;
    uint32_t Ep0DebugPollsSent;
    /* Zero-Copy DMA, Hampel spike gate, and contiguous memory diagnostics */
    uint64_t ZeroCopyUrbCount;           /* OUT URBs sent via Partial-MDL Zero-Copy */
    uint64_t CopyFallbackUrbCount;       /* OUT URBs sent via DmaBuf copy fallback */
    uint32_t FeedbackSpikeRejectedCount; /* Samples rejected by Hampel 3-pt spike gate */
    uint32_t ContiguousDmaFlags;         /* NUDDC_DMA_FLAG_* */
    /* Active tuning state */
    NUDDC_TUNING_PARAMS CurrentTuning;
} NUDDC_STATS_OUT;
NUDDC_STATIC_ASSERT(sizeof(NUDDC_STATS_OUT) == 232, "NUDDC_STATS_OUT must be 232B");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_STATS_OUT, StreamOwner) == 12, "StreamOwner offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_STATS_OUT, TotalFramesSent) == 16, "TotalFramesSent offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_STATS_OUT, FeedbackValidCount) == 48, "FeedbackValidCount offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_STATS_OUT, FbSmoothed32_32) == 80, "FbSmoothed32_32 offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_STATS_OUT, DpcCount) == 88, "DpcCount offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_STATS_OUT, ZeroCopyUrbCount) == 120, "ZeroCopyUrbCount offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_STATS_OUT, CopyFallbackUrbCount) == 128, "CopyFallbackUrbCount offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_STATS_OUT, FeedbackSpikeRejectedCount) == 136, "FeedbackSpikeRejectedCount offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_STATS_OUT, ContiguousDmaFlags) == 140, "ContiguousDmaFlags offset");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_STATS_OUT, CurrentTuning) == 144, "CurrentTuning offset");

#ifdef __cplusplus
}
#endif
