/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * pacing_core.h - Pure C fixed-point Isochronous pacing, Q16.48 zero-bias
 * Hampel 3-point spike gate + 2nd-order critically damped Feedback IIR,
 * Auto-Recapture, mid-tread 1st-order Delta-Sigma, and rate-adaptive clamping.
 *
 * Compiles cleanly in both kernel mode (_KERNEL_MODE, DISPATCH_LEVEL safe,
 * strictly zero floating-point/SSE instructions) and user-mode C/C++ unit tests.
 */
#pragma once

#if defined(_MSC_VER) && !defined(_KERNEL_MODE)
#include <intrin.h>
#endif

#include "../include/nuddc_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef NUDDC_FORCEINLINE
#if defined(_MSC_VER)
#define NUDDC_FORCEINLINE static __forceinline
#else
#define NUDDC_FORCEINLINE static inline
#endif
#endif

#ifndef NUDDC_NOINLINE_KM
#if defined(_KERNEL_MODE) && defined(_MSC_VER)
#define NUDDC_NOINLINE_KM static __declspec(noinline)
#else
#define NUDDC_NOINLINE_KM static __inline
#endif
#endif

#define NUDDC_HS_MICROFRAMES_PER_SEC       8000U
#define NUDDC_OUT_URB_POOL_VARIANTS        5U    /* OUT UrbMs in {1, 2, 4, 8, 16} => poolIdx in [0..4] */
#define NUDDC_MAX_FRAMES_PER_UFRAME_HW     97U   /* 776 B / 8 B = 97 frames/uFrame */
#define NUDDC_FB_OUTLIER_DIVISOR           200U  /* +/-0.5% (+/-5000 ppm) sanity band */
#define NUDDC_FB_RECAPTURE_CONSEC_LIMIT    3U    /* 3 consecutive same-sign >244ppm deviations trigger recapture */
#define NUDDC_PHASE_ACC_MIDTREAD_INIT      0x80000000ULL /* 0.5 sample mid-tread center */
#define NUDDC_PACING_RATE_CACHE_SLOTS      10U   /* 10 standard PCM rates: 44.1..768 kHz */
#define NUDDC_PACING_FAMILY_COUNT          2U    /* 2 clock families: 0=44.1x, 1=48x */
#define NUDDC_FB_DEFAULT_INTERVAL_MS       16U   /* Default 62.5 Hz deduplicated FB interval */

/* Dual-Stage Adaptive Crystal Lock + seed-verify / capture-glitch pacing constants */
#define NUDDC_FB_FASTMON_SHIFT_K           4U    /* 1st-order FastMon shift (alpha = 1/16) */
#define NUDDC_FB_CRYSTAL_LOCK_TICKS        256U  /* Consecutive <=12ppm updates (~4.1s @ 16ms) to lock */
#define NUDDC_FB_LOCK_ENTER_PPM            12U   /* |FastMon - Rate| <= 12 ppm stability band (2x hysteresis below 25 ppm) */
#define NUDDC_FB_LOCK_ESCAPE_PPM           25U   /* |FastMon - Rate| > 25 ppm instant unlock */
#define NUDDC_FB_LOCK_SNAP_PPM             60U   /* |FastMon - Rate| > 60 ppm Stage1 = FastMon snap */
#define NUDDC_FB_SEED_VERIFY_PPM           45U   /* PpmCache seed verification tolerance */
#define NUDDC_FB_CAPTURE_GLITCH_PPM        100U  /* 3-point Med3-Hampel startup capture glitch threshold */
#define NUDDC_FB_CONTIG_MAX_EMPTY_WINDOWS  4U    /* 4 consecutive empty 16 ms windows (64 ms) => clock loss */

/*
 * 224-byte RO/Hot-RW cache-line separated pacing state (zero implicit padding).
 * Resides at Hot + 0x718 inside NUDDC_STREAM_ENGINE:
 *   -   0..103 (Hot 0x718..0x77F): RO & startup-only fields (0 steady-state writes)
 *   - 104..167 (Hot 0x780..0x7BF): Error counters & FB-only hot mutable state
 *   - 168..223 (Hot 0x7C0..0x7F7): Q16.48 filter core + Rate32_32 (@208) + PhaseAcc32_32 (@216),
 *                                  sharing CL 0x7C0 with Engine.SubmittedFrameIndex (Hot + 0x7F8)
 */
typedef struct _NUDDC_PACING_STATE {
    /* --- 0..103 (Hot 0x718..0x77F): Steady-state RO & startup-only (0 steady writes) --- */
    uint32_t MaxFramesPerMicroframe;    /*   0..  3: Hardware ceiling (real HW: 97) */
    uint32_t SampleRateHz;              /*   4..  7 */
    int64_t  MaxRateDot16_48;           /*   8.. 15: Precomputed 0.5 ppm/s velocity cap per FB tick */
    int64_t  LockEnterThresh16_48;      /*  16.. 23: 12 ppm in Q16.48 */
    int64_t  LockEscapeThresh16_48;     /*  24.. 31: 25 ppm in Q16.48 */
    int64_t  LockSnapThresh16_48;       /*  32.. 39: 60 ppm in Q16.48 (end of Hot CL 0x700) */
    int64_t  SeedVerifyThresh16_48;     /*  40.. 47: 45 ppm in Q16.48 (start of Hot CL 0x740) */
    int64_t  CaptureGlitchThresh16_48;  /*  48.. 55: 100 ppm in Q16.48 */
    int64_t  SeedRate16_48;             /*  56.. 63: Cached seed value under 2-sample verification */
    uint64_t CaptureSum16_16;           /*  64.. 71: Startup capture arithmetic mean accumulator */
    uint32_t Nominal16_16;              /*  72.. 75: Nominal samples/uFrame in 16.16 */
    uint32_t FbMinValid16_16;           /*  76.. 79: Nominal - 0.5% */
    uint32_t FbMaxValid16_16;           /*  80.. 83: Nominal + 0.5% */
    uint32_t FbSpikeThreshold16_16;     /*  84.. 87: Nominal16_16 >> 14 (~61 ppm Hampel gate) */
    uint32_t FbRecaptureThreshold16_16; /*  88.. 91: Nominal16_16 >> 12 (~244 ppm Auto-Recapture) */
    uint32_t CaptureFramesConfig;       /*  92.. 95: Saved capture count for Auto-Recapture */
    uint32_t CaptureRemaining;          /*  96.. 99: Remaining capture-phase feedback updates */
    uint8_t  SeedVerifyPending;         /* 100: 1 while verifying PpmCache seed on first 2 updates */
    uint8_t  SeedRejected;              /* 101: 1 when stale PpmCache seed was rejected (clear cache) */
    uint8_t  FirstFeedbackApplied;      /* 102: 1 once initial feedback preload has occurred */
    uint8_t  CaptureCount;              /* 103: Count of samples accumulated (end of Hot CL 0x740) */

    /* --- 104..167 (Hot 0x780..0x7BF): Error counters & FB-only hot mutable state --- */
    int64_t  FastMon_16_48;             /* 104..111: Lightweight 1st-order FastMon (k_mon = 4) */
    uint32_t FbHist16_16[3];            /* 112..123: 3-point history for Hampel & Med3-Hampel */
    uint32_t FeedbackInvalidCount;      /* 124..127 */
    uint32_t FeedbackOutlierCount;      /* 128..131 */
    uint32_t FeedbackSpikeRejectedCount;/* 132..135 */
    uint32_t FbMin16_16;                /* 136..139 */
    uint32_t FbMax16_16;                /* 140..143 */
    uint32_t FbLast16_16;               /* 144..147 */
    uint32_t FbJitterMaxDelta16_16;     /* 148..151 */
    uint16_t CrystalStableCount;        /* 152..153: Consecutive <=12ppm updates */
    uint8_t  CrystalLocked;             /* 154: 1 while Dual-Stage Crystal Lock (k_lock) active */
    uint8_t  EffectiveActiveShiftK;     /* 155: Last applied IIR shift K (k_track or k_lock) */
    uint8_t  FbHistCount;               /* 156: 0..3 valid samples in history */
    uint8_t  FbHistPos;                 /* 157: Next circular write index (0..2) */
    uint8_t  ConsecutiveLargeDevCount;  /* 158: Consecutive same-sign >244 ppm deviations */
    int8_t   LargeDevSign;              /* 159: Sign (+1/-1) of active >244ppm deviation streak */
    uint8_t  HasLastFeedback;           /* 160: 1 once at least one valid feedback received */
    uint8_t  CaptureGlitchGuarded;      /* 161: 0=await #1, 1=await #2 Med3-Hampel, 2=anchor locked */
    uint8_t  SeedVerifyRemaining;       /* 162: Remaining verification samples (2..0) */
    uint8_t  SeedDeviateCount;          /* 163: Verification samples deviating >45ppm */
    int8_t   SeedDeviateSign;           /* 164: Sign (+1/-1) of first seed deviation */
    uint8_t  Reserved0[3];              /* 165..167: Explicit alignment pad (end of Hot CL 0x780) */

    /* --- 168..223 (Hot 0x7C0..0x7F7): Q16.48 filter core + OUT pacing frontier --- */
    uint64_t FeedbackValidCount;        /* 168..175 (start of Hot CL 0x7C0) */
    int64_t  RateDot16_48;              /* 176..183: Velocity per FB update step in Q16.48 */
    int64_t  Stage1_16_48;              /* 184..191: Critically damped cascade Stage 1 */
    int64_t  Rate16_48;                 /* 192..199: Critically damped cascade Stage 2 */
    uint64_t ReservedTailPad;           /* 200..207: Explicit 8B pad (initialized to 0ULL) */
    uint64_t Rate32_32;                 /* 208..215: Current smoothed samples/uFrame in 32.32 */
    uint64_t PhaseAcc32_32;             /* 216..223: Fractional phase accumulator (lower 32 bits) */
} NUDDC_PACING_STATE, *PNUDDC_PACING_STATE;

NUDDC_STATIC_ASSERT(sizeof(NUDDC_PACING_STATE) == 224, "NUDDC_PACING_STATE must be 224B");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_PACING_STATE, SeedVerifyThresh16_48) == 40, "Pacing CL 0x740 boundary");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_PACING_STATE, FastMon_16_48) == 104, "Pacing CL 0x780 boundary");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_PACING_STATE, FeedbackValidCount) == 168, "Pacing CL 0x7C0 boundary");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_PACING_STATE, Rate32_32) == 208, "Pacing Rate32_32 @208");
NUDDC_STATIC_ASSERT(NUDDC_OFFSET_OF(NUDDC_PACING_STATE, PhaseAcc32_32) == 216, "Pacing PhaseAcc32_32 @216");

/* Rate-dependent Dual-Stage Crystal Lock ceiling (never 9, per XU208 half-FIFO budget) */
NUDDC_FORCEINLINE uint32_t NuddcPacingMaxLockShiftK(uint32_t sampleRateHz)
{
    if (sampleRateHz >= 705600U) {
        return 5U;
    }
    if (sampleRateHz >= 352800U) {
        return 6U;
    }
    return 8U;
}

static __inline uint32_t NuddcSampleRateToBit(uint32_t rateHz)
{
    switch (rateHz) {
    case 44100U:  return NUDDC_RATE_BIT_44100;
    case 48000U:  return NUDDC_RATE_BIT_48000;
    case 88200U:  return NUDDC_RATE_BIT_88200;
    case 96000U:  return NUDDC_RATE_BIT_96000;
    case 176400U: return NUDDC_RATE_BIT_176400;
    case 192000U: return NUDDC_RATE_BIT_192000;
    case 352800U: return NUDDC_RATE_BIT_352800;
    case 384000U: return NUDDC_RATE_BIT_384000;
    case 705600U: return NUDDC_RATE_BIT_705600;
    case 768000U: return NUDDC_RATE_BIT_768000;
    default:      return 0U;
    }
}

/* Map the 10 standard PCM sample rates (44.1..768 kHz) to per-rate ppm cache slots 0..9 (-1 if unknown) */
NUDDC_FORCEINLINE int NuddcPacingSampleRateToSlot(uint32_t SampleRateHz)
{
    switch (SampleRateHz) {
    case 44100U:  return 0;
    case 48000U:  return 1;
    case 88200U:  return 2;
    case 96000U:  return 3;
    case 176400U: return 4;
    case 192000U: return 5;
    case 352800U: return 6;
    case 384000U: return 7;
    case 705600U: return 8;
    case 768000U: return 9;
    default:      return -1;
    }
}

/* Map standard PCM sample rate to clock family: 0 = 44.1x, 1 = 48x, -1 = unknown */
NUDDC_FORCEINLINE int NuddcPacingSampleRateToFamily(uint32_t SampleRateHz)
{
    int slot = NuddcPacingSampleRateToSlot(SampleRateHz);
    return (slot >= 0) ? (slot & 1) : -1;
}

static __inline int NuddcIsSupportedSampleRateV1(uint32_t rateHz)
{
    return (NuddcSampleRateToBit(rateHz) & NUDDC_RATE_MASK_V1_ALL) != 0U ? 1 : 0;
}

/* Nominal samples per HS microframe (125 us) in UAC2 16.16 fixed-point */
static __inline uint32_t NuddcCalcNominalRate16_16(uint32_t sampleRateHz)
{
    uint64_t num = (((uint64_t)sampleRateHz) << 16) + (NUDDC_HS_MICROFRAMES_PER_SEC / 2U);
    return (uint32_t)(num / NUDDC_HS_MICROFRAMES_PER_SEC);
}

/* Nominal samples per HS microframe (125 us) in 32.32 fixed-point (< 0.00002 ppm error) */
static __inline uint64_t NuddcCalcNominalRate32_32(uint32_t sampleRateHz)
{
    uint64_t num = (((uint64_t)sampleRateHz) << 32) + (NUDDC_HS_MICROFRAMES_PER_SEC / 2U);
    return num / NUDDC_HS_MICROFRAMES_PER_SEC;
}

/* Nominal samples per HS microframe (125 us) in signed Q16.48 (overflow-safe split) */
static __inline int64_t NuddcCalcNominalRate16_48(uint32_t sampleRateHz)
{
    uint64_t q    = (uint64_t)(sampleRateHz / NUDDC_HS_MICROFRAMES_PER_SEC);
    uint64_t r    = (uint64_t)(sampleRateHz % NUDDC_HS_MICROFRAMES_PER_SEC);
    uint64_t frac = ((r << 48) + (NUDDC_HS_MICROFRAMES_PER_SEC / 2U)) / NUDDC_HS_MICROFRAMES_PER_SEC;
    return (int64_t)((q << 48) + frac);
}

/* Symmetric branchless round-to-nearest right shift (0 branches, 0 lfence, 0 INT64_MIN/MAX UB) */
#if defined(_KERNEL_MODE) && defined(ALLOC_PRAGMA)
#pragma code_seg(".text$03hot")
#endif
NUDDC_NOINLINE_KM int64_t NuddcRoundShift64(int64_t diff, uint32_t shiftK)
{
    uint64_t mask = (uint64_t)(diff >> 63);
    uint64_t mag  = ((uint64_t)diff ^ mask) - mask;
    uint64_t half = (1ULL << shiftK) >> 1;
    uint64_t res  = (mag + half) >> shiftK;
    return (int64_t)((res ^ mask) - mask);
}
#if defined(_KERNEL_MODE) && defined(ALLOC_PRAGMA)
#pragma code_seg()
#endif

/* Clear Crystal Lock + Type-2 velocity state cleanly while preserving converged Rate16_48 */
NUDDC_NOINLINE_KM void NuddcPacingClearCrystalLock(NUDDC_PACING_STATE* s)
{
    s->CrystalLocked      = 0U;
    s->CrystalStableCount = 0U;
    s->RateDot16_48       = 0LL;
}

/* Track consecutive empty 16 ms Contiguous FB windows; clear Crystal Lock at 4 windows (64 ms) */
NUDDC_FORCEINLINE void NuddcPacingOnContiguousEmptyWindow(
    NUDDC_PACING_STATE* s,
    uint8_t* consecEmptyWin)
{
    uint8_t cnt = *consecEmptyWin;
    if (cnt < (NUDDC_FB_CONTIG_MAX_EMPTY_WINDOWS - 1U)) {
        *consecEmptyWin = (uint8_t)(cnt + 1U);
        return;
    }
    *consecEmptyWin = (uint8_t)NUDDC_FB_CONTIG_MAX_EMPTY_WINDOWS;
    NuddcPacingClearCrystalLock(s);
}

/* Compute rounded 1x family base Q16.48 clock rate from a converged rate at rateSlot (0..9) */
NUDDC_FORCEINLINE int64_t NuddcPacingRateToFamilyBase16_48(int8_t rateSlot, int64_t rate16_48)
{
    if (rateSlot < 0 || rateSlot >= (int8_t)NUDDC_PACING_RATE_CACHE_SLOTS || rate16_48 <= 0LL) {
        return 0LL;
    }
    return NuddcRoundShift64(rate16_48, (uint32_t)rateSlot >> 1);
}

/* Clear all per-rate slots and family base belonging to one crystal family (0=44.1x, 1=48x) */
static __inline void NuddcPacingClearFamilyCacheSlots(
    int family,
    int64_t* cachedRates16_48,
    uint8_t* cachedRatesValid,
    int64_t* cachedFamilyBase16_48,
    uint8_t* cachedFamilyValid)
{
    int s;

    if ((family != 0 && family != 1) ||
        cachedRates16_48 == NULL || cachedRatesValid == NULL ||
        cachedFamilyBase16_48 == NULL || cachedFamilyValid == NULL) {
        return;
    }
    for (s = family; s < (int)NUDDC_PACING_RATE_CACHE_SLOTS; s += 2) {
        cachedRatesValid[s] = 0U;
        cachedRates16_48[s] = 0LL;
    }
    cachedFamilyValid[family]     = 0U;
    cachedFamilyBase16_48[family] = 0LL;
}

/* Store converged rate & family base while clearing stale sibling slots in the same crystal family */
static __inline void NuddcPacingStoreFamilyCacheSlots(
    int8_t rateSlot,
    int64_t rate16_48,
    int64_t* cachedRates16_48,
    uint8_t* cachedRatesValid,
    int64_t* cachedFamilyBase16_48,
    uint8_t* cachedFamilyValid)
{
    int family;

    if (rateSlot < 0 || rateSlot >= (int8_t)NUDDC_PACING_RATE_CACHE_SLOTS || rate16_48 <= 0LL ||
        cachedRates16_48 == NULL || cachedRatesValid == NULL ||
        cachedFamilyBase16_48 == NULL || cachedFamilyValid == NULL) {
        return;
    }
    family = (int)rateSlot & 1;
    NuddcPacingClearFamilyCacheSlots(
        family,
        cachedRates16_48,
        cachedRatesValid,
        cachedFamilyBase16_48,
        cachedFamilyValid
    );
    cachedRates16_48[rateSlot]    = rate16_48;
    cachedRatesValid[rateSlot]    = 1U;
    cachedFamilyBase16_48[family] = NuddcPacingRateToFamilyBase16_48(rateSlot, rate16_48);
    cachedFamilyValid[family]     = 1U;
}

/*
 * Pure branchless/register 3-point median for uint32_t Hampel spike gate:
 *   med(a, b, c) = max(min(a, b), min(max(a, b), c))
 * Compiles to 3 cmp + 4 cmov (0 memory accesses, 0 /Qspectre lfence,
 * 0 Page 3 iTLB call on the 62.5 Hz steady-state UltraPure Feedback DPC).
 */
NUDDC_FORCEINLINE uint32_t NuddcMedian3U32(uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t lo = (a < b) ? a : b;
    uint32_t hi = (a < b) ? b : a;
    uint32_t m  = (hi < c) ? hi : c;
    return (lo > m) ? lo : m;
}

/* Quantize requested OUT URB length to valid power-of-2 set {1, 2, 4, 8, 16} (round down) */
NUDDC_FORCEINLINE uint32_t NuddcQuantizeUrbMs(uint32_t reqUrbMs)
{
    if (reqUrbMs <= 1U) {
        return 1U;
    }
    if (reqUrbMs < 4U) {
        return 2U;
    }
    if (reqUrbMs < 8U) {
        return 4U;
    }
    if (reqUrbMs < 16U) {
        return 8U;
    }
    return 16U;
}

/* Map valid OUT UrbMs {1, 2, 4, 8, 16} to slot pool index {0, 1, 2, 3, 4} */
NUDDC_FORCEINLINE uint32_t NuddcUrbMsToPoolIndex(uint32_t urbMs)
{
#if defined(_MSC_VER)
    if (urbMs > 0U && urbMs <= 16U && (urbMs & (urbMs - 1U)) == 0U) {
        unsigned long idx = 0UL;
        _BitScanReverse(&idx, (unsigned long)urbMs);
        return (uint32_t)idx;
    }
    return 1U;
#else
    switch (urbMs) {
    case 1U:  return 0U;
    case 2U:  return 1U;
    case 4U:  return 2U;
    case 8U:  return 3U;
    case 16U: return 4U;
    default:  return 1U;
    }
#endif
}

/*
 * TA-T2-3: Resolve cached EffectiveOutPoolIdx in [0..4] from EffectiveUrbMs and PoolOutVariants.
 * Always returns a value strictly in [0 .. NUDDC_OUT_URB_POOL_VARIANTS - 1] and strictly
 * < poolOutVariants whenever poolOutVariants > 0.
 */
NUDDC_FORCEINLINE uint8_t NuddcResolveEffectiveOutPoolIdx(
    uint32_t effectiveUrbMs,
    uint8_t poolOutVariants)
{
    uint32_t idx    = NuddcUrbMsToPoolIndex(effectiveUrbMs);
    uint32_t maxVar = (uint32_t)poolOutVariants;

    if (maxVar > NUDDC_OUT_URB_POOL_VARIANTS) {
        maxVar = NUDDC_OUT_URB_POOL_VARIANTS;
    }
    if (maxVar > 0U && idx >= maxVar) {
        idx = maxVar - 1U;
    }
    return (uint8_t)idx;
}

/*
 * TA-T1-3: Scale consecutive OUT URB error threshold by UrbMs to enforce a uniform
 * >= 128 ms fault window across {1, 2, 4, 8, 16} ms URBs
 * ({1->128, 2->64, 4->32, 8->16, 16->8}; pure 0-DIV shift, floor >= 8).
 */
NUDDC_FORCEINLINE uint32_t NuddcCalcMaxConsecOutErrors(uint32_t urbMs)
{
    uint32_t poolIdx = NuddcUrbMsToPoolIndex(urbMs);
    uint32_t limit   = 128U >> poolIdx;
    return (limit < 8U) ? 8U : limit;
}

/* Quantize requested Feedback IN URB length to valid set {4, 8, 16} (round down) */
NUDDC_FORCEINLINE uint32_t NuddcQuantizeFbUrbMs(uint32_t reqFbUrbMs)
{
    if (reqFbUrbMs < 8U) {
        return 4U;
    }
    if (reqFbUrbMs < 16U) {
        return 8U;
    }
    return 16U;
}

/* Map valid Feedback FbUrbMs {4, 8, 16} to slot pool index {0, 1, 2} */
NUDDC_FORCEINLINE uint32_t NuddcFbUrbMsToPoolIndex(uint32_t fbUrbMs)
{
    return (fbUrbMs == 4U) ? 0U : ((fbUrbMs == 8U) ? 1U : 2U);
}

/*
 * 64-bit overflow-proof Spectre-V1 bounds mask for Isoch OUT frame counts.
 * Returns 0xFFFFFFFFU when totalFrames <= min(dmaBufBytes / 8, maxFramesLimit),
 * else 0U. Uses data-dependent arithmetic masking so /Qspectre emits 0 lfence
 * inside hot NuddcPrepareOutSlotLocked while clamping speculative OOB reads to 0.
 */
NUDDC_FORCEINLINE uint32_t NuddcOutBoundsSpectreMask64(
    uint32_t totalFrames,
    uint32_t dmaBufBytes,
    uint32_t maxFramesLimit)
{
    uint32_t dmaMaxFrames = dmaBufBytes / NUDDC_FRAME_STRIDE_BYTES;
    uint32_t bound        = (dmaMaxFrames < maxFramesLimit) ? dmaMaxFrames : maxFramesLimit;
    uint64_t oobBit       = ((uint64_t)bound - (uint64_t)totalFrames) >> 63;
    return (uint32_t)oobBit - 1U;
}

#if defined(_KERNEL_MODE) && defined(ALLOC_PRAGMA)
#pragma code_seg("PAGE")
#define NUDDC_PACING_PAGED_CODE() PAGED_CODE()
#else
#define NUDDC_PACING_PAGED_CODE() ((void)0)
#endif

/*
 * Apply rate-adaptive safety clamping:
 *   - 44.1..192 kHz:   UrbMs <= 16 (default 16), Queue <= 6, FbUrbMs <= 16 (auto 16), K <= 7
 *   - 352.8 / 384 kHz: UrbMs <= 8, Queue <= 3 (8 ms) / <= 4 (<= 4 ms), FbUrbMs <= 16 (auto 16),
 *                      UltraPure k2 <= 5 / Legacy k <= 3
 *   - >= 705.6 kHz:    UrbMs <= 1, Queue <= 4, FbUrbMs <= 4  (auto 4),
 *                      UltraPure k2 <= 4 / Legacy k <= 3
 *   - RateChangePrerollMs <= 500 ms (ASIO), ExtFlags masked to request bits (NUDDC_EXT_REQ_MASK).
 */
static __inline void NuddcTuningApplyClamp(NUDDC_TUNING_PARAMS* p, uint32_t sampleRateHz)
{
    uint32_t maxUrbMs   = NUDDC_MAX_URB_MS; /* 16 ms for <= 192 kHz */
    uint32_t maxQueue   = 6U;
    uint32_t maxFbUrbMs = 16U;
    uint32_t autoFbMs   = 16U;
    uint32_t maxK       = NUDDC_MAX_IIR_SHIFT_K;
    uint32_t effUrb;
    uint32_t effQueue;
    uint32_t effK;
    uint32_t effFbUrb;
    uint32_t clamped = 0U;

    NUDDC_PACING_PAGED_CODE();

    if (p == NULL) {
        return;
    }

    /* Normalize discrete mode fields first so rate clamps see canonical modes */
    if (p->PacingMode > NUDDC_PACING_INFRA_BLK16) {
        p->PacingMode = NUDDC_PACING_DELTA_SIGMA_1ST;
    }
    if (p->StartMode > NUDDC_START_ASAP) {
        p->StartMode = NUDDC_START_EXPLICIT_FRAME;
    }
    p->ZeroCopyMode       = (p->ZeroCopyMode != 0U) ? 1U : 0U;
    p->FbPhaseAlign       = (p->FbPhaseAlign != 0U) ? 1U : 0U;
    p->FeedbackFilterMode = (p->FeedbackFilterMode <= NUDDC_FB_FILTER_ULTRAPURE_2)
                          ? p->FeedbackFilterMode
                          : NUDDC_FB_FILTER_ULTRAPURE_2;
    p->AsioSimdMode       = (p->AsioSimdMode <= NUDDC_SIMD_NOSIMD_NT)
                          ? p->AsioSimdMode
                          : NUDDC_SIMD_SSE2_NT;
    p->TelemetryMode      = (p->TelemetryMode <= NUDDC_TELEM_FULL)
                          ? p->TelemetryMode
                          : NUDDC_TELEM_SILENT;
    if (p->TargetAsioCpuIndex != NUDDC_CPU_UNCHANGED && p->TargetAsioCpuIndex >= 64U) {
        p->TargetAsioCpuIndex = NUDDC_CPU_UNCHANGED;
    }

    if (sampleRateHz >= 705600U) {
        maxUrbMs   = 1U;
        maxQueue   = 4U;
        maxFbUrbMs = 4U;
        autoFbMs   = 4U;
        maxK       = (p->FeedbackFilterMode == NUDDC_FB_FILTER_ULTRAPURE_2) ? 4U : 3U;
    } else if (sampleRateHz >= 352800U) {
        maxUrbMs   = 8U;
        maxQueue   = 4U;
        maxFbUrbMs = 16U;
        autoFbMs   = 16U;
        maxK       = (p->FeedbackFilterMode == NUDDC_FB_FILTER_ULTRAPURE_2) ? 5U : 3U;
    }

    effUrb = NuddcQuantizeUrbMs(p->UrbMs);
    if (effUrb > maxUrbMs) {
        effUrb = maxUrbMs;
    }
    if (effUrb != p->UrbMs) {
        clamped |= NUDDC_CLAMP_URB_MS;
    }

    if (sampleRateHz >= 352800U && sampleRateHz < 705600U && effUrb >= 8U) {
        maxQueue = 3U;
    }

    effQueue = p->UrbQueueCount;
    if (effQueue < NUDDC_MIN_QUEUE_COUNT) {
        effQueue = NUDDC_MIN_QUEUE_COUNT;
    } else if (effQueue > maxQueue) {
        effQueue = maxQueue;
    }
    if (effQueue != p->UrbQueueCount) {
        clamped |= NUDDC_CLAMP_QUEUE_COUNT;
    }

    effK = p->FeedbackIirShiftK;
    if (effK > maxK) {
        effK = maxK;
    }
    if (effK != p->FeedbackIirShiftK) {
        clamped |= NUDDC_CLAMP_IIR_SHIFT_K;
    }

    if (p->FbUrbMs == NUDDC_FB_URB_MS_AUTO) {
        effFbUrb = autoFbMs;
    } else {
        effFbUrb = NuddcQuantizeFbUrbMs(p->FbUrbMs);
        if (effFbUrb > maxFbUrbMs) {
            effFbUrb = maxFbUrbMs;
        }
        if (effFbUrb != p->FbUrbMs) {
            clamped |= NUDDC_CLAMP_FB_URB_MS;
        }
    }

    if (p->FeedbackCaptureFrames < NUDDC_MIN_CAPTURE_FRAMES) {
        p->FeedbackCaptureFrames = NUDDC_MIN_CAPTURE_FRAMES;
        clamped |= NUDDC_CLAMP_CAPTURE_FRAMES;
    } else if (p->FeedbackCaptureFrames > NUDDC_MAX_CAPTURE_FRAMES) {
        p->FeedbackCaptureFrames = NUDDC_MAX_CAPTURE_FRAMES;
        clamped |= NUDDC_CLAMP_CAPTURE_FRAMES;
    }

    if (p->StartMarginFrames < NUDDC_MIN_START_MARGIN) {
        p->StartMarginFrames = NUDDC_MIN_START_MARGIN;
        clamped |= NUDDC_CLAMP_START_MARGIN;
    } else if (p->StartMarginFrames > NUDDC_MAX_START_MARGIN) {
        p->StartMarginFrames = NUDDC_MAX_START_MARGIN;
        clamped |= NUDDC_CLAMP_START_MARGIN;
    }

    /* Synthetic ABX EP0 polling removed; always keep streaming EP0 strictly silent (0). */
    if (p->DebugEp0PollMs != 0U) {
        p->DebugEp0PollMs = 0U;
        clamped |= NUDDC_CLAMP_EP0_POLL_MS;
    }

    if (p->RateChangePrerollMs > NUDDC_MAX_PREROLL_MS) {
        p->RateChangePrerollMs = (uint16_t)NUDDC_MAX_PREROLL_MS;
        clamped |= NUDDC_CLAMP_PREROLL_MS;
    }

    /* Preserve only valid live request bits (strip transient NUDDC_EXT_REQ_PREROLL_EXPLICIT, reserved, and status bits). */
    p->ExtFlags = (uint16_t)(p->ExtFlags & NUDDC_EXT_REQ_LIVE_MASK);

    /* Infra-Pace Blk16 requires exact 128-pkt (16 ms) OUT URB; <16 ms falls back to Delta-Sigma 1st */
    if (p->PacingMode == NUDDC_PACING_INFRA_BLK16 && effUrb < 16U) {
        clamped |= NUDDC_CLAMP_PACING_MODE;
    }

    p->EffectiveUrbMs      = effUrb;
    p->EffectiveQueueCount = effQueue;
    p->EffectiveIirShiftK  = effK;
    p->EffectiveFbUrbMs    = effFbUrb;
    p->ClampedFlags        = clamped;
}

/*
 * Rounded integer WaveRT period in milliseconds (64-bit overflow-safe):
 *   periodMsRound = ((uint64_t)periodFrames * 1000ULL + (sampleRateHz / 2U)) / sampleRateHz
 * Prevents fractional 44.1x periods (e.g. 44.1 kHz 8 ms = 352 frames -> 7.98 ms)
 * from flooring down a full millisecond.
 */
static __inline uint32_t NuddcCalcWasapiPeriodMsRound(
    uint32_t sampleRateHz,
    uint32_t periodFrames)
{
    NUDDC_PACING_PAGED_CODE();
    if (sampleRateHz == 0U) {
        return 0U;
    }
    return (uint32_t)(
        (((uint64_t)periodFrames * 1000ULL) + (uint64_t)(sampleRateHz / 2U)) /
        (uint64_t)sampleRateHz
    );
}

/* Guard Shared 10 ms streams when KSSTATE_RUN precedes the first SetWritePacket */
static __inline uint32_t NuddcResolveWasapiEffPacketMode(
    uint32_t sampleRateHz,
    uint32_t bufferFrames,
    uint32_t notificationCount,
    uint32_t isPacketMode)
{
    NUDDC_PACING_PAGED_CODE();
    if (isPacketMode != 0U) {
        return 1U;
    }
    if (notificationCount >= 2U && sampleRateHz > 0U && bufferFrames > 0U) {
        uint32_t periodFrames = bufferFrames / notificationCount;
        if (periodFrames > 0U &&
            NuddcCalcWasapiPeriodMsRound(sampleRateHz, periodFrames) == 10U) {
            return 1U;
        }
    }
    return 0U;
}

/*
 * Unified exact integer frame-domain WaveRT safety predicate (strictly PAGE / PASSIVE_LEVEL):
 *   - Event-driven (notificationCount >= 2):
 *       ceil(sampleRateHz * U * (Q + 1) * 1000100ULL / 1000000000ULL) <= periodFrames + 1
 *       (strict +100 ppm crystal margin; protects 44.1k 48ms 2116f and 192k 64ms +81.4ppm cliff
 *        while unlocking foobar2000 100ms Event -> 16xQ2 and 44.1k 64ms 2822f -> 16xQ3).
 *       For Shared (isPacketMode != 0) or short periods (periodMsRound <= 12 ms), also enforces
 *       render-margin guard: U * Q <= max(2, periodMsRound * 3 / 4) (Shared 10ms = 2xQ3, RAW 3ms = 1xQ2).
 *   - Push / single-notification (notificationCount < 2):
 *       ceil(sampleRateHz * U * (Q + 1) * 1000500ULL / 1000000000ULL) <= periodFrames
 *       (strict +500 ppm; 160ms cyclic buffer P=80ms yields 16xQ3 + Blk16).
 */
static __inline int NuddcIsWasapiUrbQueueSafe(
    uint32_t sampleRateHz,
    uint32_t periodFrames,
    uint32_t notificationCount,
    uint32_t isPacketMode,
    uint32_t urbMs,
    uint32_t queueCount)
{
    uint64_t ppmScale;
    uint64_t num;
    uint64_t reqFrames;
    uint64_t limitFrames;

    NUDDC_PACING_PAGED_CODE();

    if (sampleRateHz == 0U || periodFrames == 0U || urbMs == 0U || queueCount == 0U) {
        return 0;
    }

    if (notificationCount >= 2U) {
        uint32_t periodMsRound = NuddcCalcWasapiPeriodMsRound(sampleRateHz, periodFrames);
        if (isPacketMode != 0U || periodMsRound <= 12U) {
            uint32_t maxInFlightMs = (periodMsRound * 3U) / 4U;
            if (maxInFlightMs < NUDDC_MIN_QUEUE_COUNT) {
                maxInFlightMs = NUDDC_MIN_QUEUE_COUNT;
            }
            if ((urbMs * queueCount) > maxInFlightMs) {
                return 0;
            }
        }
        ppmScale    = 1000100ULL;
        limitFrames = (uint64_t)periodFrames + 1ULL;
    } else {
        ppmScale    = 1000500ULL;
        limitFrames = (uint64_t)periodFrames;
    }

    num       = (uint64_t)sampleRateHz * (uint64_t)urbMs * (uint64_t)(queueCount + 1U) * ppmScale;
    reqFrames = (num + 999999999ULL) / 1000000000ULL;
    return (reqFrames <= limitFrames) ? 1 : 0;
}

/*
 * Unified WaveRT safe (UrbMs, QueueCount) solver shared identically by
 * NuddcTuningApplyClampForWasapiEx and NuddcCalcPoolGeometry (dual query).
 * Preserves larger power-of-2 URB granularity down to Q2 first, then clamps QueueCount.
 */
static __inline void NuddcCalcWasapiSafeUrbQueue(
    uint32_t sampleRateHz,
    uint32_t periodFrames,
    uint32_t notificationCount,
    uint32_t isPacketMode,
    uint32_t reqUrbMs,
    uint32_t reqQueueCount,
    uint32_t* outUrbMs,
    uint32_t* outQueueCount)
{
    uint32_t effUrb   = NuddcQuantizeUrbMs(reqUrbMs);
    uint32_t effQueue = reqQueueCount;

    NUDDC_PACING_PAGED_CODE();

    if (effQueue < NUDDC_MIN_QUEUE_COUNT) {
        effQueue = NUDDC_MIN_QUEUE_COUNT;
    } else if (effQueue > NUDDC_MAX_QUEUE_COUNT) {
        effQueue = NUDDC_MAX_QUEUE_COUNT;
    }

    if (sampleRateHz > 0U) {
        while (effUrb > NUDDC_MIN_URB_MS &&
               NuddcIsWasapiUrbQueueSafe(
                   sampleRateHz,
                   periodFrames,
                   notificationCount,
                   isPacketMode,
                   effUrb,
                   NUDDC_MIN_QUEUE_COUNT) == 0) {
            effUrb >>= 1;
        }
        while (effQueue > NUDDC_MIN_QUEUE_COUNT &&
               NuddcIsWasapiUrbQueueSafe(
                   sampleRateHz,
                   periodFrames,
                   notificationCount,
                   isPacketMode,
                   effUrb,
                   effQueue) == 0) {
            effQueue--;
        }
    }

    if (outUrbMs != NULL) {
        *outUrbMs = effUrb;
    }
    if (outQueueCount != NULL) {
        *outQueueCount = effQueue;
    }
}

/*
 * WaveRT-aware dynamic in-flight URB clamp using exact integer frame-domain bounds
 * (NuddcIsWasapiUrbQueueSafe / NuddcCalcWasapiSafeUrbQueue) and continuous preroll cap:
 *   - Shared 10 ms (notif=2, isPacketMode=1): 2ms x Q3, Preroll=0
 *   - RAW     3 ms (notif=2):                 1ms x Q2, Preroll=0
 *   - Excl    8 ms (notif=2, isPacketMode=0): 2ms x Q3, Preroll<=16ms (incl. 44.1k 352f)
 *   - Excl   16 ms (notif=2, isPacketMode=0): 4ms x Q3, Preroll<=32ms
 *   - Excl   48 ms 44.1k (2116f):             8ms x Q3 (16xQ2 safely rejected at +100 ppm)
 *   - Excl   48 ms 48/96/192k:               16ms x Q2 (62.5 Hz)
 *   - Excl   50 ms (foobar 100 ms buf):      16ms x Q2 (62.5 Hz + Blk16)
 *   - Excl   64 ms 44.1k (2822f)/48k/96k:    16ms x Q3 (62.5 Hz + Blk16)
 *   - Excl   64 ms 192k (12288f):            16ms x Q2 (+81.4 ppm cliff safely protected)
 *   - Push  160 ms (P=80 ms, notif=0):       16ms x Q3 (+500 ppm + Blk16)
 *
 * isPacketMode:
 *   - 0U: Non-packet WaveRT stream (WASAPI Exclusive Event-Driven or Push)
 *   - 1U: Packet-based WaveRT stream (WASAPI Shared via SetWritePacket -> force Preroll=0)
 *   - 2U: Legacy auto-detect (conservative: treat notif>=2 && periodMsRound<20 as Shared)
 */
static __inline void NuddcTuningApplyClampForWasapiEx(
    NUDDC_TUNING_PARAMS* p,
    uint32_t sampleRateHz,
    uint32_t waveRtBufferFrames,
    uint32_t notificationCount,
    uint32_t isPacketMode)
{
    uint32_t periodFrames;
    uint32_t periodMsRound;
    uint32_t effPacketMode;
    uint32_t effUrb;
    uint32_t effQueue;
    uint32_t origEffUrb;
    uint32_t origEffQueue;

    NUDDC_PACING_PAGED_CODE();

    if (p == NULL) {
        return;
    }

    NuddcTuningApplyClamp(p, sampleRateHz);

    if (sampleRateHz == 0U || waveRtBufferFrames == 0U) {
        return;
    }

    if (notificationCount >= 2U) {
        periodFrames = waveRtBufferFrames / notificationCount;
    } else {
        /* Push mode (0) or single-notification (1): treat half the cyclic buffer as safe lookahead */
        periodFrames = waveRtBufferFrames / 2U;
    }

    periodMsRound = NuddcCalcWasapiPeriodMsRound(sampleRateHz, periodFrames);
    effPacketMode = (isPacketMode == 1U ||
                     (isPacketMode >= 2U && notificationCount >= 2U && periodMsRound < 20U))
                  ? 1U : 0U;

    origEffUrb   = p->EffectiveUrbMs;
    origEffQueue = p->EffectiveQueueCount;
    effUrb       = origEffUrb;
    effQueue     = origEffQueue;

    NuddcCalcWasapiSafeUrbQueue(
        sampleRateHz,
        periodFrames,
        notificationCount,
        effPacketMode,
        origEffUrb,
        origEffQueue,
        &effUrb,
        &effQueue
    );

    if (effUrb != origEffUrb || effQueue != origEffQueue) {
        p->EffectiveUrbMs      = effUrb;
        p->EffectiveQueueCount = effQueue;
        p->ClampedFlags       |= NUDDC_CLAMP_WAVERT_BUFFER;
        if (effUrb != p->UrbMs) {
            p->ClampedFlags |= NUDDC_CLAMP_URB_MS;
        }
        if (effQueue != p->UrbQueueCount) {
            p->ClampedFlags |= NUDDC_CLAMP_QUEUE_COUNT;
        }
    }

    /* Re-check Infra-Pace Blk16 fallback after WaveRT URB clamping */
    if (p->PacingMode == NUDDC_PACING_INFRA_BLK16 && p->EffectiveUrbMs < 16U) {
        p->ClampedFlags |= NUDDC_CLAMP_PACING_MODE;
    }

    /*
     * Enforce continuous WASAPI RateChangePrerollMs safety using periodMsRound:
     *   - WASAPI Shared Packet-based (isPacketMode==1), short RAW (<8 ms), or legacy auto (<20 ms):
     *     force 0 ms so audiodg.exe / tight RAW hosts are never starved of notification events.
     *   - WASAPI Exclusive Event-Driven >= 8 ms (isPacketMode==0): continuous cap
     *     min(200, periodMsRound * 2) (fixes 44.1k 8ms 352f -> 0ms drop and 19->20ms jump).
     *   - Push / single-notification (notificationCount < 2): cap to <= 200 ms.
     */
    {
        uint32_t maxWasapiPrerollMs;
        if (effPacketMode != 0U ||
            (notificationCount >= 2U && periodMsRound < 8U)) {
            maxWasapiPrerollMs = 0U;
        } else if (notificationCount >= 2U) {
            if (periodMsRound >= (NUDDC_MAX_WASAPI_EXCL_PREROLL_MS / 2U)) {
                maxWasapiPrerollMs = NUDDC_MAX_WASAPI_EXCL_PREROLL_MS;
            } else {
                maxWasapiPrerollMs = periodMsRound * 2U;
            }
        } else {
            maxWasapiPrerollMs = NUDDC_MAX_WASAPI_EXCL_PREROLL_MS;
        }

        if ((uint32_t)p->RateChangePrerollMs > maxWasapiPrerollMs) {
            p->RateChangePrerollMs = (uint16_t)maxWasapiPrerollMs;
            p->ClampedFlags       |= NUDDC_CLAMP_PREROLL_MS;
        }
    }
}

/* Backward-compatible 4-argument wrapper (conservative legacy auto packet-mode rule) */
static __inline void NuddcTuningApplyClampForWasapi(
    NUDDC_TUNING_PARAMS* p,
    uint32_t sampleRateHz,
    uint32_t waveRtBufferFrames,
    uint32_t notificationCount)
{
    NUDDC_PACING_PAGED_CODE();
    NuddcTuningApplyClampForWasapiEx(p, sampleRateHz, waveRtBufferFrames, notificationCount, 2U);
}

/*
 * Flag NUDDC_CLAMP_ZERO_COPY when ZeroCopyMode is requested on a non-32-bit
 * packed WASAPI stream (16-bit = 4 B/frame, 24-bit packed = 6 B/frame) that must
 * expand PCM into DmaBuf instead of issuing Partial-MDL Zero-Copy DMA.
 */
static __inline void NuddcTuningApplyZeroCopyStrideClamp(
    NUDDC_TUNING_PARAMS* p,
    uint8_t frameStrideBytes)
{
    NUDDC_PACING_PAGED_CODE();
    if (p == NULL) {
        return;
    }
    if (p->ZeroCopyMode != 0U &&
        frameStrideBytes != 0U &&
        frameStrideBytes != (uint8_t)NUDDC_FRAME_STRIDE_BYTES) {
        p->ClampedFlags |= NUDDC_CLAMP_ZERO_COPY;
    }
}

/*
 * When Sparse 1-pkt FB IN is actively running on the wire (16 ms stride),
 * report EffectiveFbUrbMs = 16U and set NUDDC_CLAMP_FB_URB_MS if the caller
 * explicitly requested a shorter contiguous FB length (4 or 8 ms).
 */
static __inline void NuddcTuningApplySparseFbEffective(
    NUDDC_TUNING_PARAMS* p,
    uint8_t fbSparseActive)
{
    NUDDC_PACING_PAGED_CODE();
    if (p == NULL || fbSparseActive == 0U) {
        return;
    }
    p->EffectiveFbUrbMs = 16U;
    if (p->FbUrbMs != NUDDC_FB_URB_MS_AUTO && p->FbUrbMs != 16U) {
        p->ClampedFlags |= NUDDC_CLAMP_FB_URB_MS;
    }
}

/* Ultra-Quiet optimal defaults (requested base values stay invariant across all rates;
 * NuddcTuningApplyClamp dynamically computes rate-safe EffectiveUrbMs / EffectiveIirShiftK) */
static __inline void NuddcTuningInitDefaults(NUDDC_TUNING_PARAMS* out, uint32_t sampleRateHz)
{
    NUDDC_PACING_PAGED_CODE();
    if (out == NULL) {
        return;
    }

    out->UrbMs                 = 16U;
    out->UrbQueueCount         = 3U;
    out->FeedbackCaptureFrames = 4U;
    out->FeedbackIirShiftK     = 6U;

    out->PacingMode          = NUDDC_PACING_DELTA_SIGMA_1ST;
    out->StartMode           = NUDDC_START_EXPLICIT_FRAME;
    out->StartMarginFrames   = NUDDC_DEFAULT_START_MARGIN;
    out->DebugEp0PollMs      = 0U;
    out->TargetAsioCpuIndex  = NUDDC_CPU_UNCHANGED;
    out->ZeroCopyMode        = 1U;
    out->FbUrbMs             = NUDDC_FB_URB_MS_AUTO;
    out->FbPhaseAlign        = 1U;
    out->FeedbackFilterMode  = NUDDC_FB_FILTER_ULTRAPURE_2;
    out->AsioSimdMode        = NUDDC_SIMD_SSE2_NT;
    out->TelemetryMode       = NUDDC_TELEM_SILENT;
    out->TuningGeneration    = 1U;
    out->RateChangePrerollMs = (uint16_t)NUDDC_DEFAULT_PREROLL_MS;
    out->ExtFlags            = (uint16_t)NUDDC_EXT_REQ_DEFAULT_MASK;

    NuddcTuningApplyClamp(out, sampleRateHz);
}

/*
 * Compact ASIO ring capacity sized for worst-case maxUrb(rate), maxQ(rate), AND full
 * live --batch promotion headroom (liveBatch >= 8U) so starting playback at Batch=1x
 * never silently clamps subsequent live --batch 2/4/8 back to 1x:
 *   - 44.1/48k buf=1024 -> 32768 (256 KB = 64 pages < typical 96-entry L1 dTLB = 0% miss, fits live 8x)
 *   - 352.8k buf<=512 -> 32768 / buf>=1024 -> 65536; 384k buf<=256 -> 32768 / buf>=512 -> 65536 (8 ms headroom + live 8x)
 *   - All buf >= 2048 (2048/3072/3528/4096/6144/7056/8192) -> 65536 (full live-Batch headroom)
 */
static __inline uint32_t NuddcCalcCompactAsioRingCap(
    uint32_t rateHz,
    uint32_t asioBufFrames,
    uint32_t batchMult)
{
    const uint32_t liveBatch = 8U;
    uint32_t maxUrbMs       = (rateHz >= 705600U) ? 1U : (rateHz >= 352800U) ? 8U : 16U;
    uint32_t maxQ           = (rateHz >= 352800U) ? 4U : 6U;
    uint32_t maxFramesPerMs = (rateHz + 999U) / 1000U;
    uint32_t maxInFlight    = (maxUrbMs * maxFramesPerMs * maxQ) + 64U;
    uint32_t batchBuf       = (liveBatch + 1U) * asioBufFrames;
    uint32_t inflightPlus   = maxInFlight + (liveBatch * asioBufFrames);
    uint32_t maxTargetFill  = (batchBuf > inflightPlus) ? batchBuf : inflightPlus;
    uint32_t fourBuf        = 4U * asioBufFrames;
    uint32_t twoTarget      = 2U * maxTargetFill;
    uint32_t minNeeded      = (fourBuf > twoTarget) ? fourBuf : twoTarget;
    uint32_t cap            = 16384U;

    NUDDC_PACING_PAGED_CODE();
    (void)batchMult;

    while (cap < minNeeded && cap < NUDDC_RING_CAPACITY_FRAMES) {
        cap <<= 1;
    }
    if (cap > NUDDC_RING_CAPACITY_FRAMES) {
        cap = NUDDC_RING_CAPACITY_FRAMES;
    }
    return cap;
}

/*
 * Precompute 0.5 ppm/s velocity cap in Q16.48 per fbIntervalMs tick:
 *   round(nominalRate16_48 * fbIntervalMs / 2,000,000,000), floored at >= 1.
 * Overflow-safe 64-bit split handles all rates up to 768 kHz and 1..16+ ms intervals.
 */
static __inline int64_t NuddcPacingCalcMaxRateDot16_48(
    uint32_t sampleRateHz,
    uint32_t fbIntervalMs)
{
    uint64_t nom;
    uint64_t q;
    uint64_t r;
    uint64_t cap;

    NUDDC_PACING_PAGED_CODE();

    if (sampleRateHz == 0U) {
        return 1LL;
    }
    if (fbIntervalMs == 0U) {
        fbIntervalMs = NUDDC_FB_DEFAULT_INTERVAL_MS;
    }
    nom = (uint64_t)NuddcCalcNominalRate16_48(sampleRateHz);
    q   = nom / 2000000000ULL;
    r   = nom % 2000000000ULL;
    cap = (q * (uint64_t)fbIntervalMs) +
          (((r * (uint64_t)fbIntervalMs) + 1000000000ULL) / 2000000000ULL);
    if (cap == 0ULL) {
        cap = 1ULL;
    }
    return (int64_t)cap;
}

static __inline void NuddcPacingSetFbIntervalMs(
    NUDDC_PACING_STATE* s,
    uint32_t fbIntervalMs)
{
    int64_t cap;

    NUDDC_PACING_PAGED_CODE();

    if (s == NULL) {
        return;
    }
    cap = NuddcPacingCalcMaxRateDot16_48(s->SampleRateHz, fbIntervalMs);
    s->MaxRateDot16_48 = cap;
    if (s->RateDot16_48 > cap) {
        s->RateDot16_48 = cap;
    } else if (s->RateDot16_48 < -cap) {
        s->RateDot16_48 = -cap;
    }
}

/*
 * Cross-Rate Unified 44.1x / 48x PPM Cache scaling (PASSIVE_LEVEL / PAGE).
 * Family 0 = 44.1x (even slots 0,2,4,6,8); Family 1 = 48x (odd slots 1,3,5,7,9).
 * Sanity-clamps the 1x base clock strictly within +/-500 ppm BEFORE octave shift
 * (overflow-safe up to 768 kHz, < 1e-9 ppm scaling precision, zero cross-family bleed).
 */
static __inline int64_t NuddcPacingScaleFamilyBaseToRate16_48(
    uint32_t targetSampleRateHz,
    int64_t familyBase16_48)
{
    int      slot = NuddcPacingSampleRateToSlot(targetSampleRateHz);
    uint32_t oct;
    uint32_t baseRateHz;
    int64_t  baseNom;
    int64_t  baseTol500;
    int64_t  clampedBase;

    NUDDC_PACING_PAGED_CODE();

    if (slot < 0 || familyBase16_48 <= 0LL) {
        return 0LL;
    }
    oct         = (uint32_t)slot >> 1;
    baseRateHz  = ((slot & 1) != 0) ? 48000U : 44100U;
    baseNom     = NuddcCalcNominalRate16_48(baseRateHz);
    baseTol500  = baseNom / 2000LL; /* Exact +/-500 ppm */
    clampedBase = familyBase16_48;
    if (clampedBase < (baseNom - baseTol500)) {
        clampedBase = baseNom - baseTol500;
    } else if (clampedBase > (baseNom + baseTol500)) {
        clampedBase = baseNom + baseTol500;
    }
    return clampedBase << oct;
}

static __inline int64_t NuddcPacingResolveCacheSeed16_48(
    uint32_t targetSampleRateHz,
    const int64_t* cachedRates16_48,
    const uint8_t* cachedRatesValid,
    const int64_t* cachedFamilyBase16_48,
    const uint8_t* cachedFamilyValid)
{
    int slot = NuddcPacingSampleRateToSlot(targetSampleRateHz);
    int family;

    NUDDC_PACING_PAGED_CODE();

    if (slot < 0 || slot >= (int)NUDDC_PACING_RATE_CACHE_SLOTS) {
        return 0LL;
    }
    if (cachedRates16_48 != NULL && cachedRatesValid != NULL &&
        cachedRatesValid[slot] != 0U && cachedRates16_48[slot] > 0LL) {
        return cachedRates16_48[slot];
    }
    family = slot & 1;
    if (cachedFamilyBase16_48 != NULL && cachedFamilyValid != NULL &&
        cachedFamilyValid[family] != 0U && cachedFamilyBase16_48[family] > 0LL) {
        return NuddcPacingScaleFamilyBaseToRate16_48(
            targetSampleRateHz,
            cachedFamilyBase16_48[family]
        );
    }
    return 0LL;
}

static __inline void NuddcPacingInit(
    NUDDC_PACING_STATE* s,
    uint32_t sampleRateHz,
    uint32_t outMaxPacketBytes,
    uint32_t captureFrames)
{
    uint32_t maxFrames;
    uint32_t tol;
    uint32_t spikeThr;
    uint32_t recapThr;
    int64_t  nom16_48;

    NUDDC_PACING_PAGED_CODE();

    if (s == NULL) {
        return;
    }

    s->SampleRateHz = sampleRateHz;

    maxFrames = outMaxPacketBytes / NUDDC_FRAME_STRIDE_BYTES;
    if (maxFrames == 0U) {
        maxFrames = NUDDC_MAX_FRAMES_PER_UFRAME_HW;
    }
    s->MaxFramesPerMicroframe = maxFrames;

    s->Nominal16_16 = NuddcCalcNominalRate16_16(sampleRateHz);
    tol = s->Nominal16_16 / NUDDC_FB_OUTLIER_DIVISOR;
    if (tol == 0U) {
        tol = 1U;
    }
    s->FbMinValid16_16 = (s->Nominal16_16 > tol) ? (s->Nominal16_16 - tol) : 1U;
    s->FbMaxValid16_16 = s->Nominal16_16 + tol;

    /* Hampel spike threshold ~61 ppm (Nominal >> 14) and Auto-Recapture ~244 ppm (Nominal >> 12) */
    spikeThr = s->Nominal16_16 >> 14;
    if (spikeThr < 2U) {
        spikeThr = 2U;
    }
    recapThr = s->Nominal16_16 >> 12;
    if (recapThr < 4U) {
        recapThr = 4U;
    }
    s->FbSpikeThreshold16_16     = spikeThr;
    s->FbRecaptureThreshold16_16 = recapThr;

    nom16_48           = NuddcCalcNominalRate16_48(sampleRateHz);
    s->Stage1_16_48    = nom16_48;
    s->Rate16_48       = nom16_48;
    s->RateDot16_48    = 0LL;
    s->MaxRateDot16_48 = NuddcPacingCalcMaxRateDot16_48(sampleRateHz, NUDDC_FB_DEFAULT_INTERVAL_MS);
    s->FastMon_16_48   = nom16_48;
    s->SeedRate16_48 = 0LL;
    s->Rate32_32    = (uint64_t)((nom16_48 + 0x8000LL) >> 16);

    /* Precompute Q16.48 ppm thresholds once at init (zero DIV in DPC hot path) */
    {
        uint64_t ppm1_16_48 = ((uint64_t)nom16_48) / 1000000ULL;
        if (ppm1_16_48 == 0ULL) {
            ppm1_16_48 = 1ULL;
        }
        s->LockEnterThresh16_48     = (int64_t)(ppm1_16_48 * (uint64_t)NUDDC_FB_LOCK_ENTER_PPM);
        s->LockEscapeThresh16_48    = (int64_t)(ppm1_16_48 * (uint64_t)NUDDC_FB_LOCK_ESCAPE_PPM);
        s->LockSnapThresh16_48      = (int64_t)(ppm1_16_48 * (uint64_t)NUDDC_FB_LOCK_SNAP_PPM);
        s->SeedVerifyThresh16_48    = (int64_t)(ppm1_16_48 * (uint64_t)NUDDC_FB_SEED_VERIFY_PPM);
        s->CaptureGlitchThresh16_48 = (int64_t)(ppm1_16_48 * (uint64_t)NUDDC_FB_CAPTURE_GLITCH_PPM);
    }

    /* Mid-tread 0.5-sample center initialization: symmetric [-0.5, +0.5] FIFO deviation */
    s->PhaseAcc32_32 = NUDDC_PHASE_ACC_MIDTREAD_INIT;

    if (captureFrames < NUDDC_MIN_CAPTURE_FRAMES) {
        captureFrames = NUDDC_MIN_CAPTURE_FRAMES;
    } else if (captureFrames > NUDDC_MAX_CAPTURE_FRAMES) {
        captureFrames = NUDDC_MAX_CAPTURE_FRAMES;
    }
    s->CaptureSum16_16          = 0ULL;
    s->CaptureRemaining         = captureFrames;
    s->CaptureFramesConfig      = captureFrames;
    s->CrystalStableCount       = 0U;
    s->CrystalLocked            = 0U;
    s->EffectiveActiveShiftK    = 0U;
    s->CaptureCount             = 0U;
    s->CaptureGlitchGuarded     = 0U;
    s->SeedVerifyPending        = 0U;
    s->SeedVerifyRemaining      = 0U;
    s->SeedDeviateCount         = 0U;
    s->SeedDeviateSign          = 0;
    s->SeedRejected             = 0U;
    s->LargeDevSign             = 0;
    s->FbHist16_16[0]           = 0U;
    s->FbHist16_16[1]           = 0U;
    s->FbHist16_16[2]           = 0U;
    s->FbHistCount              = 0U;
    s->FbHistPos                = 0U;
    s->ConsecutiveLargeDevCount = 0U;
    s->FirstFeedbackApplied     = 0U;
    s->HasLastFeedback          = 0U;
    s->Reserved0[0]             = 0U;
    s->Reserved0[1]             = 0U;
    s->Reserved0[2]             = 0U;
    s->ReservedTailPad          = 0ULL;

    s->FeedbackValidCount         = 0ULL;
    s->FeedbackInvalidCount       = 0U;
    s->FeedbackOutlierCount       = 0U;
    s->FeedbackSpikeRejectedCount = 0U;
    s->FbMin16_16                 = 0xFFFFFFFFU;
    s->FbMax16_16                 = 0U;
    s->FbLast16_16                = 0U;
    s->FbJitterMaxDelta16_16      = 0U;
}

/*
 * Pre-load pacing filter from a previously converged per-rate crystal ppm rate
 * (Q16.48), immediately arming the 3-point Hampel spike gate and skipping startup
 * capture hunting (0.00s slew on same/cached-rate starts & seeks).
 *
 * Validates CachedRate16_48 against the initialized +/-0.5% nominal sanity bounds
 * before seeding; returns TRUE if seeded, FALSE if out-of-range (leaving normal
 * capture state intact).
 */
static __inline BOOLEAN NuddcPacingSeedFromCachedRate(
    PNUDDC_PACING_STATE State,
    int64_t CachedRate16_48)
{
    int64_t  min16_48;
    int64_t  max16_48;
    uint32_t seed16_16;

    NUDDC_PACING_PAGED_CODE();

    if (State == NULL || State->SampleRateHz == 0U || CachedRate16_48 <= 0) {
        return FALSE;
    }
    if (State->FbMinValid16_16 == 0U ||
        State->FbMaxValid16_16 < State->FbMinValid16_16 ||
        State->FbMaxValid16_16 >= 0x7FFFFFFFU) {
        return FALSE;
    }

    min16_48 = (int64_t)(((uint64_t)State->FbMinValid16_16) << 32);
    max16_48 = (int64_t)(((uint64_t)State->FbMaxValid16_16) << 32);
    if (CachedRate16_48 < min16_48 || CachedRate16_48 > max16_48) {
        return FALSE;
    }

    seed16_16 = (uint32_t)((CachedRate16_48 + 0x80000000LL) >> 32);

    State->Stage1_16_48             = CachedRate16_48;
    State->Rate16_48                = CachedRate16_48;
    State->RateDot16_48             = 0LL;
    State->FastMon_16_48            = CachedRate16_48;
    State->SeedRate16_48            = CachedRate16_48;
    State->Rate32_32                = (uint64_t)((CachedRate16_48 + 0x8000LL) >> 16);
    State->FbHist16_16[0]           = seed16_16;
    State->FbHist16_16[1]           = seed16_16;
    State->FbHist16_16[2]           = seed16_16;
    State->FbHistCount              = 3U;
    State->FbHistPos                = 0U;
    State->ConsecutiveLargeDevCount = 0U;
    State->LargeDevSign             = 0;
    State->CrystalStableCount       = 0U;
    State->CrystalLocked            = 0U;
    State->CaptureSum16_16          = 0ULL;
    State->CaptureCount             = 0U;
    State->CaptureGlitchGuarded     = 0U;
    /* Arm 2-sample verification against stale PpmCache seed (>45 ppm rejects & recaptures) */
    State->SeedVerifyPending        = 1U;
    State->SeedVerifyRemaining      = 2U;
    State->SeedDeviateCount         = 0U;
    State->SeedDeviateSign          = 0;
    State->SeedRejected             = 0U;
    State->FirstFeedbackApplied     = 1U;
    State->CaptureRemaining         = 0U;

    return TRUE;
}

#if defined(_KERNEL_MODE) && defined(ALLOC_PRAGMA)
#pragma code_seg()
#endif

/*
 * Bit-perfect pure-integer expansion of packed 16-bit (4 B/frame) or 24-bit packed
 * (6 B/frame) little-endian stereo PCM into XMOS 32-bit LE MSB-aligned wire frames
 * (8 B/frame). Must remain strictly outside PAGE (invoked under SpinLock at
 * DISPATCH_LEVEL from NuddcCopyRingFramesToDmaCold), zero FPU/XMM, UB-free shifts.
 */
NUDDC_FORCEINLINE void NuddcExpandPcmFramesToS32(
    int32_t* dstS32,
    const uint8_t* srcBytes,
    uint32_t frameCount,
    uint8_t frameStrideBytes)
{
    uint32_t f;

    if (dstS32 == NULL || srcBytes == NULL || frameCount == 0U) {
        return;
    }

    if (frameStrideBytes == 4U) {
        const uint16_t* s16 = (const uint16_t*)srcBytes;
        for (f = 0U; f < frameCount; ++f) {
            dstS32[0] = (int32_t)(((uint32_t)s16[0]) << 16);
            dstS32[1] = (int32_t)(((uint32_t)s16[1]) << 16);
            s16    += 2;
            dstS32 += 2;
        }
    } else if (frameStrideBytes == 6U) {
        const uint8_t* p = srcBytes;
        for (f = 0U; f < frameCount; ++f) {
            uint32_t l = ((uint32_t)p[0] << 8)  | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 24);
            uint32_t r = ((uint32_t)p[3] << 8)  | ((uint32_t)p[4] << 16) | ((uint32_t)p[5] << 24);
            dstS32[0] = (int32_t)l;
            dstS32[1] = (int32_t)r;
            p      += 6;
            dstS32 += 2;
        }
    }
}

/*
 * Pure-integer 0-DIV C1 cubic smoothstep stop-fade helpers (Q2.30).
 * Strictly outside PAGE (invoked under SpinLock at DISPATCH_LEVEL from
 * NuddcPrepareOutPostrollLockedCold), zero FPU/SSE, zero signed overflow.
 */
#define NUDDC_Q30_ONE  0x40000000U /* 1.0 in unsigned Q2.30 (1 << 30) */
#define NUDDC_Q30_HALF 0x20000000U /* 0.5 in unsigned Q2.30 (1 << 29) */

/*
 * Precompute Q30 phase step du = round(2^30 / (fadeFrames + 1)) ONCE at PASSIVE_LEVEL
 * so fade frame 0 starts at u = 1/(N+1) (just below 1.0) and frame N-1 lands at
 * u = N/(N+1) (just above 0.0), followed seamlessly by pure 0 post-roll silence.
 */
NUDDC_FORCEINLINE uint32_t NuddcSmoothstepCalcStepQ30(uint32_t fadeFrames)
{
    uint64_t denom;

    if (fadeFrames == 0U) {
        return NUDDC_Q30_ONE;
    }
    denom = (uint64_t)fadeFrames + 1ULL;
    return (uint32_t)((((uint64_t)NUDDC_Q30_ONE) + (denom >> 1)) / denom);
}

/*
 * 0-DIV exact C1 cubic smoothstep fade-down gain in Q30:
 *   g(u) = 1 - (3*u^2 - 2*u^3) = 1 - u^2 * (3 - 2*u),  u in [0, 2^30]
 * Computes exact s(u) = floor((u^2 * (3*Q - 2*u) + 2^59) / 2^60) with <= 0.5 ULP
 * accuracy, guaranteed monotonicity across all u in [0, 2^30], zero division,
 * zero FPU/SSE, and zero overflow for any uint32_t uQ30.
 */
NUDDC_FORCEINLINE uint32_t NuddcSmoothstepFadeDownQ30(uint32_t uQ30)
{
    uint64_t u2;
    uint32_t sQ30;

    if (uQ30 >= NUDDC_Q30_ONE) {
        return 0U;
    }

    u2 = (uint64_t)uQ30 * (uint64_t)uQ30;
#if defined(_MSC_VER) && defined(_M_X64)
    /* 2^5 * (3*Q - 2*u) = (0x60000000 - u) << 6; high 64 bits of u2*a = floor(u^2*(3Q-2u)/2^59) */
    {
        uint64_t a = ((uint64_t)(0x60000000U - uQ30)) << 6;
        sQ30 = (uint32_t)((UnsignedMultiplyHigh(u2, a) + 1ULL) >> 1);
    }
#else
    /* Portable exact 60x32 split: bit-identical to x64 UnsignedMultiplyHigh path */
    {
        uint64_t a    = (3ULL << 30) - (2ULL * (uint64_t)uQ30);
        uint64_t hi   = u2 >> 30;
        uint64_t lo   = u2 & 0x3FFFFFFFULL;
        uint64_t prod = (hi * a) + ((lo * a) >> 30);
        sQ30 = (uint32_t)((prod + (uint64_t)NUDDC_Q30_HALF) >> 30);
    }
#endif
    return NUDDC_Q30_ONE - sQ30;
}

/*
 * Overflow-proof Q30 signed 32-bit PCM sample scaling (0 DIV, 0 FPU/SSE).
 * Caller supplies gainQ30 in [0, NUDDC_Q30_ONE] (as returned by NuddcSmoothstepFadeDownQ30).
 * Safely handles INT32_MIN (-2147483648), INT32_MAX, 0, -1, +1 with zero overflow
 * and zero sign flip across all gainQ30 in [0, NUDDC_Q30_ONE].
 */
NUDDC_FORCEINLINE int32_t NuddcScaleS32ByQ30(int32_t sample, uint32_t gainQ30)
{
    return (int32_t)(((int64_t)sample * (int64_t)gainQ30) >> 30);
}

/*
 * 0-DIV exact fixed-point division helper: round((dSum * 2^32) / cnt) for cnt in [1..16].
 * Uses 64-bit precomputed reciprocals round(2^64 / cnt) with 32x64 split multiply and
 * power-of-2 index masking ((cnt - 1U) & 15U): 0 ULP error for |dSum| < 429,496,729
 * (>850x worst-case 768 kHz +/-5000 ppm x 16), 0 overflow, 0 div/idiv, 0 XMM, 0 lfence.
 */
NUDDC_NOINLINE_KM int64_t NuddcDivSmallToQ32(int64_t dSum, uint32_t cnt)
{
    static const uint64_t kRecip64[16] = {
        0x0000000000000000ULL, /*  1 (handled directly below) */
        0x8000000000000000ULL, /*  2: round(2^64 /  2) */
        0x5555555555555555ULL, /*  3: round(2^64 /  3) */
        0x4000000000000000ULL, /*  4: round(2^64 /  4) */
        0x3333333333333333ULL, /*  5: round(2^64 /  5) */
        0x2AAAAAAAAAAAAAABULL, /*  6: round(2^64 /  6) */
        0x2492492492492492ULL, /*  7: round(2^64 /  7) */
        0x2000000000000000ULL, /*  8: round(2^64 /  8) */
        0x1C71C71C71C71C72ULL, /*  9: round(2^64 /  9) */
        0x199999999999999AULL, /* 10: round(2^64 / 10) */
        0x1745D1745D1745D1ULL, /* 11: round(2^64 / 11) */
        0x1555555555555555ULL, /* 12: round(2^64 / 12) */
        0x13B13B13B13B13B1ULL, /* 13: round(2^64 / 13) */
        0x1249249249249249ULL, /* 14: round(2^64 / 14) */
        0x1111111111111111ULL, /* 15: round(2^64 / 15) */
        0x1000000000000000ULL  /* 16: round(2^64 / 16) */
    };
    uint64_t signMask;
    uint64_t mag;
    uint64_t recip;
    uint64_t pHi;
    uint64_t pLo;
    uint64_t q;

    if (cnt <= 1U) {
        return (int64_t)((uint64_t)dSum << 32);
    }
    signMask = (uint64_t)(dSum >> 63);
    mag      = ((uint64_t)dSum ^ signMask) - signMask;
    recip    = kRecip64[(cnt - 1U) & 15U];
    pHi      = mag * (recip >> 32);
    pLo      = mag * (recip & 0xFFFFFFFFULL);
    q        = pHi + ((pLo + 0x80000000ULL) >> 32);
    return (int64_t)((q ^ signMask) - signMask);
}

static __inline void NuddcPacingResetIntervalStats(NUDDC_PACING_STATE* s)
{
    if (s == NULL) {
        return;
    }
    s->FeedbackInvalidCount       = 0U;
    s->FeedbackOutlierCount       = 0U;
    s->FeedbackSpikeRejectedCount = 0U;
    s->FbMin16_16                 = 0xFFFFFFFFU;
    s->FbMax16_16                 = 0U;
    s->FbJitterMaxDelta16_16      = 0U;
    s->HasLastFeedback            = 0U;
}

/* Cold helper: snap filter state & re-arm Capture on stale seed or >244ppm clock step */
NUDDC_NOINLINE_KM void NuddcPacingSnapAndRecapture(
    NUDDC_PACING_STATE* s,
    uint32_t fb16_16,
    int64_t fb16_48,
    uint32_t effectiveIirShiftK,
    uint8_t resetHist)
{
    s->Stage1_16_48             = fb16_48;
    s->Rate16_48                = fb16_48;
    s->FastMon_16_48            = fb16_48;
    s->Rate32_32                = (uint64_t)((fb16_48 + 0x8000LL) >> 16);
    s->CaptureSum16_16          = (uint64_t)fb16_16;
    s->CaptureCount             = 1U;
    s->CaptureGlitchGuarded     = 0U;
    s->CaptureRemaining         = (s->CaptureFramesConfig > 1U)
                                ? (s->CaptureFramesConfig - 1U)
                                : 0U;
    s->ConsecutiveLargeDevCount = 0U;
    s->LargeDevSign             = 0;
    NuddcPacingClearCrystalLock(s);
    s->EffectiveActiveShiftK    = (uint8_t)effectiveIirShiftK;
    if (resetHist != 0U || s->CaptureRemaining > 0U) {
        s->FbHist16_16[0] = fb16_16;
        s->FbHistCount    = 1U;
        s->FbHistPos      = 1U;
    }
}

/*
 * Cold startup helper: 0-DIV 3-point Med3-Hampel Inlier Mean Capture (+0 B struct growth).
 *   - Sample #0: store s0 in FbHist16_16[0].
 *   - Sample #1: within +/-100 ppm -> 0-DIV 2-pt mean; >100 ppm -> if final sample (cfg==2)
 *     pick closer to nominal + sanitize history, else retain (s0, s1) for Sample #2 gate.
 *   - Sample #2: Med3 outlier gate + 0-DIV arithmetic mean of all inliers (|si - med| <= 100 ppm):
 *     3 inliers => 0.000% normal degradation; 2 inliers => 0.0000 ppm residue for #0/#1/#2 spike.
 *   - Sample #3+: accept within +/-100 ppm of clean anchor via 0-DIV running mean, else reject.
 *   - Mandatory history sanitize whenever any spike is rejected prevents Hampel window leakage.
 */
NUDDC_NOINLINE_KM void NuddcPacingCaptureStep(
    NUDDC_PACING_STATE* s,
    uint32_t fb16_16,
    int64_t fb16_48,
    uint32_t effectiveIirShiftK)
{
    uint8_t  sanitizeAll = 0U;
    uint32_t sanitizeVal = fb16_16;
    uint8_t  updateRate  = 1U;
    int64_t  newRate     = fb16_48;

    if (s->FirstFeedbackApplied == 0U || s->CaptureCount == 0U) {
        s->FbHist16_16[0]       = fb16_16;
        s->FbHistCount          = 1U;
        s->FbHistPos            = 1U;
        s->CaptureSum16_16      = (uint64_t)fb16_16;
        s->CaptureCount         = 1U;
        s->CaptureGlitchGuarded = 0U;
        s->FirstFeedbackApplied = 1U;
    } else if (s->CaptureGlitchGuarded == 0U) {
        /* Sample #1 */
        uint32_t s0      = s->FbHist16_16[0];
        int64_t  s0_48   = (int64_t)(((uint64_t)s0) << 32);
        int64_t  diff01  = fb16_48 - s0_48;
        int64_t  absDiff = (diff01 >= 0) ? diff01 : -diff01;

        s->FbHist16_16[1]       = fb16_16;
        s->FbHistCount          = 2U;
        s->FbHistPos            = 2U;
        s->CaptureGlitchGuarded = 1U;

        if (absDiff <= s->CaptureGlitchThresh16_48) {
            int64_t dSum = (int64_t)(uint64_t)fb16_16 - (int64_t)(uint64_t)s0;
            newRate                 = s0_48 + NuddcDivSmallToQ32(dSum, 2U);
            s->CaptureSum16_16      = (uint64_t)s0 + (uint64_t)fb16_16;
            s->CaptureCount         = 2U;
        } else {
            uint32_t nom     = s->Nominal16_16;
            uint32_t dist0   = (s0 >= nom) ? (s0 - nom) : (nom - s0);
            uint32_t dist1   = (fb16_16 >= nom) ? (fb16_16 - nom) : (nom - fb16_16);
            uint32_t clean16 = (dist1 <= dist0) ? fb16_16 : s0;

            newRate = (int64_t)(((uint64_t)clean16) << 32);
            if (s->CaptureRemaining <= 1U) {
                /* CaptureFramesConfig == 2 final sample: commit closer-to-nominal + sanitize */
                s->CaptureSum16_16      = (uint64_t)clean16;
                s->CaptureCount         = 1U;
                s->CaptureGlitchGuarded = 2U;
                sanitizeAll             = 1U;
                sanitizeVal             = clean16;
            }
        }
    } else if (s->CaptureGlitchGuarded == 1U) {
        /* Sample #2: 3-point Med3-Hampel Inlier Mean (loops over FbHist16_16[0..2] => 0 stack array, 0 /GS) */
        uint32_t med;
        int64_t  med48;
        int64_t  thr48     = s->CaptureGlitchThresh16_48;
        uint64_t inlierSum = 0ULL;
        int64_t  dSum      = 0LL;
        uint32_t inlierCnt = 0U;
        uint32_t k;

        s->FbHist16_16[2] = fb16_16;
        med   = NuddcMedian3U32(s->FbHist16_16[0], s->FbHist16_16[1], fb16_16);
        med48 = (int64_t)(((uint64_t)med) << 32);

        for (k = 0U; k < 3U; ++k) {
            uint32_t si = s->FbHist16_16[k];
            int64_t  d  = (int64_t)(((uint64_t)si) << 32) - med48;
            int64_t  ad = (d >= 0) ? d : -d;
            if (ad <= thr48) {
                inlierSum += (uint64_t)si;
                dSum      += (int64_t)(uint64_t)si - (int64_t)(uint64_t)med;
                inlierCnt++;
            }
        }

        /* med is one of FbHist16_16[0..2], so |med - med| == 0 <= thr48 guarantees inlierCnt >= 1 */
        newRate                 = med48 + NuddcDivSmallToQ32(dSum, inlierCnt);
        s->CaptureSum16_16      = inlierSum;
        s->CaptureCount         = (uint8_t)inlierCnt;
        s->CaptureGlitchGuarded = 2U;

        if (inlierCnt < 3U) {
            sanitizeAll = 1U;
            sanitizeVal = (uint32_t)((newRate + 0x80000000LL) >> 32);
        }
    } else {
        /* Sample #3+ (CaptureFramesConfig >= 4): validate against clean Rate16_48 anchor */
        int64_t diff   = fb16_48 - s->Rate16_48;
        int64_t absDif = (diff >= 0) ? diff : -diff;

        if (absDif > s->CaptureGlitchThresh16_48) {
            /* Reject spike and sanitize history so it cannot leak into steady Hampel gate */
            updateRate  = 0U;
            sanitizeAll = 1U;
            sanitizeVal = (uint32_t)((s->Rate16_48 + 0x80000000LL) >> 32);
        } else {
            uint32_t base = s->Nominal16_16;
            int64_t  dSum;

            if (s->CaptureCount < (uint8_t)NUDDC_MAX_CAPTURE_FRAMES) {
                s->CaptureSum16_16 += (uint64_t)fb16_16;
                s->CaptureCount++;
            }
            dSum    = (int64_t)s->CaptureSum16_16 -
                      ((int64_t)(uint64_t)s->CaptureCount * (int64_t)(uint64_t)base);
            newRate = (int64_t)(((uint64_t)base) << 32) +
                      NuddcDivSmallToQ32(dSum, (uint32_t)s->CaptureCount);
        }
    }

    if (updateRate != 0U) {
        s->Stage1_16_48  = newRate;
        s->Rate16_48     = newRate;
        s->FastMon_16_48 = newRate;
    }

    if (sanitizeAll != 0U) {
        s->FbHist16_16[0] = sanitizeVal;
        s->FbHist16_16[1] = sanitizeVal;
        s->FbHist16_16[2] = sanitizeVal;
        s->FbHistCount    = 3U;
        s->FbHistPos      = 0U;
    }

    s->Rate32_32 = (uint64_t)((s->Rate16_48 + 0x8000LL) >> 16);
    if (s->CaptureRemaining > 0U) {
        s->CaptureRemaining--;
    }
    s->ConsecutiveLargeDevCount = 0U;
    s->LargeDevSign             = 0;
    NuddcPacingClearCrystalLock(s);
    s->EffectiveActiveShiftK    = (uint8_t)effectiveIirShiftK;
}

/*
 * TA-T2-4: Cold helpers in default non-paged .text (/Os in Release).
 * - NuddcPacingColdPath: 2-sample PpmCache seed verification + startup capture + Legacy 1st-order mode.
 *   Called BEFORE the steady-state sanity-gate range branch so steady-state UltraPure
 *   NuddcPacingUpdateFeedbackEx executes 0 cold calls and 0 lfence under /Qspectre.
 *   Returns: 0 = outlier rejected, 1 = handled (caller updates telemetry & returns 1),
 *            2 = seed verify passed with CaptureRemaining==0 & UltraPure (fall through).
 * - NuddcPacingOnLargeDevCold: same-sign >244 ppm streak tracking & Auto-Recapture reset.
 */
#if defined(_KERNEL_MODE) && defined(_MSC_VER) && !defined(DBG)
#pragma optimize("s", on)
#endif
NUDDC_NOINLINE_KM int NuddcPacingColdPath(
    NUDDC_PACING_STATE* s,
    uint32_t fb16_16,
    int64_t fb16_48,
    uint32_t effectiveIirShiftK,
    uint32_t filterMode)
{
    uint8_t seedRejectedNow = 0U;

    /* 1. Sanity Gate (+/-0.5% = +/-5000 ppm) */
    if (fb16_16 < s->FbMinValid16_16 || fb16_16 > s->FbMaxValid16_16) {
        s->RateDot16_48 = 0LL;
        s->FeedbackOutlierCount++;
        return 0;
    }

    /* Always push valid-range sample into 3-point history before CaptureStep/Hampel */
    s->FbHist16_16[s->FbHistPos] = fb16_16;
    {
        uint8_t nextPos = (uint8_t)(s->FbHistPos + 1U);
        s->FbHistPos = (nextPos >= 3U) ? 0U : nextPos;
    }
    if (s->FbHistCount < 3U) {
        s->FbHistCount++;
    }

    if (s->SeedVerifyPending != 0U) {
        int64_t seedDiff    = fb16_48 - s->SeedRate16_48;
        int64_t absSeedDiff = (seedDiff >= 0) ? seedDiff : -seedDiff;
        int8_t  seedSign    = (seedDiff >= 0) ? (int8_t)1 : (int8_t)(-1);

        if (s->SeedVerifyRemaining > 0U) {
            s->SeedVerifyRemaining--;
        }

        if (absSeedDiff > s->SeedVerifyThresh16_48) {
            if (s->SeedDeviateCount == 0U || s->SeedDeviateSign == seedSign) {
                s->SeedDeviateCount++;
                s->SeedDeviateSign = seedSign;
            }
        }

        if (s->SeedDeviateCount >= 2U) {
            s->SeedVerifyPending   = 0U;
            s->SeedVerifyRemaining = 0U;
            s->SeedDeviateCount    = 0U;
            s->SeedDeviateSign     = 0;
            s->SeedRejected        = 1U;
            NuddcPacingSnapAndRecapture(s, fb16_16, fb16_48, effectiveIirShiftK, 1U);
            seedRejectedNow        = 1U;
        } else if (s->SeedVerifyRemaining == 0U) {
            s->SeedVerifyPending = 0U;
            s->SeedDeviateCount  = 0U;
            s->SeedDeviateSign   = 0;
        }
    }

    if (seedRejectedNow == 0U) {
        if (s->CaptureRemaining > 0U) {
            NuddcPacingCaptureStep(s, fb16_16, fb16_48, effectiveIirShiftK);
        } else if (filterMode != NUDDC_FB_FILTER_ULTRAPURE_2) {
            s->Rate16_48               += NuddcRoundShift64(fb16_48 - s->Rate16_48, effectiveIirShiftK);
            s->Stage1_16_48             = s->Rate16_48;
            s->FastMon_16_48            = s->Rate16_48;
            s->ConsecutiveLargeDevCount = 0U;
            s->LargeDevSign             = 0;
            NuddcPacingClearCrystalLock(s);
            s->EffectiveActiveShiftK    = (uint8_t)effectiveIirShiftK;
            s->Rate32_32                = (uint64_t)((s->Rate16_48 + 0x8000LL) >> 16);
        } else {
            return 2;
        }
    }

    return 1;
}

NUDDC_NOINLINE_KM int NuddcPacingOnLargeDevCold(
    NUDDC_PACING_STATE* s,
    uint32_t fb16_16,
    int64_t fb16_48,
    uint32_t curRate16_16,
    uint32_t rateDev,
    uint32_t effectiveIirShiftK)
{
    int8_t devSign;

    if (rateDev <= s->FbRecaptureThreshold16_16) {
        s->ConsecutiveLargeDevCount = 0U;
        s->LargeDevSign             = 0;
        return 0;
    }

    devSign = (fb16_16 >= curRate16_16) ? (int8_t)1 : (int8_t)(-1);

    if (s->ConsecutiveLargeDevCount == 0U || s->LargeDevSign == devSign) {
        if (s->ConsecutiveLargeDevCount < NUDDC_FB_RECAPTURE_CONSEC_LIMIT) {
            s->ConsecutiveLargeDevCount++;
        }
    } else {
        s->ConsecutiveLargeDevCount = 1U;
    }
    s->LargeDevSign = devSign;

    if (s->ConsecutiveLargeDevCount >= NUDDC_FB_RECAPTURE_CONSEC_LIMIT) {
        NuddcPacingSnapAndRecapture(s, fb16_16, fb16_48, effectiveIirShiftK, 0U);
        return 1;
    }
    return 0;
}
#if defined(_KERNEL_MODE) && defined(_MSC_VER) && !defined(DBG)
#pragma optimize("", on)
#endif

/*
 * Two-stage Capture + Q16.48 Feedback filter (pure 64-bit integer, zero FPU).
 * - 2-sample PpmCache seed verification (>45 ppm same-sign rejects stale seed in 32 ms).
 * - 0-DIV 3-point Med3-Hampel Inlier Mean Capture (+/-100 ppm startup glitch immunity + history sanitize).
 * - Same-sign 3-consecutive (>244 ppm) Auto-Recapture (immune to alternating bipolar spikes).
 * - filterMode == NUDDC_FB_FILTER_ULTRAPURE_2:
 *     Zero-bias Hampel 3-point spike gate (passes raw fb16_16 on accept -> 0 DC bias),
 *     2nd-order critically damped cascade IIR with symmetric rounding, and
 *     Dual-Stage Adaptive Crystal Lock (FastMon k_mon=4; 256 updates <=12 ppm locks to
 *     k_lock = min(k_track + 2, rateMaxLockK [8/6/5]); >25 ppm unlocks immediately,
 *     >60 ppm snaps Stage1 = FastMon).
 * - filterMode == NUDDC_FB_FILTER_LEGACY_1ST:
 *     Symmetric-rounded 1st-order IIR (Dual-Stage Crystal Lock disabled; keeps Stage1/FastMon
 *     and FbHist warm for glitchless live tuning switching).
 *
 * Returns 1 if fb16_16 was accepted and incorporated, 0 if rejected as outlier or spike.
 */
#if defined(_KERNEL_MODE) && defined(ALLOC_PRAGMA)
#pragma code_seg(".text$03hot")
#endif
static __inline int NuddcPacingUpdateFeedbackEx(
    NUDDC_PACING_STATE* s,
    uint32_t fb16_16,
    uint32_t effectiveIirShiftK,
    uint32_t filterMode)
{
    int64_t  fb16_48;
    uint32_t curRate16_16;
    uint32_t rateDev;
    uint32_t activeK;

    if (s == NULL) {
        return 0;
    }

    if (effectiveIirShiftK > NUDDC_MAX_IIR_SHIFT_K) {
        effectiveIirShiftK = NUDDC_MAX_IIR_SHIFT_K;
    }

    fb16_48 = (int64_t)(((uint64_t)fb16_16) << 32);

    /* Startup SeedVerify / Capture & Legacy 1st-order mode (checked before range gate -> 0 hot lfence) */
    if ((s->SeedVerifyPending |
         (uint8_t)(s->CaptureRemaining != 0U) |
         (uint8_t)(filterMode != NUDDC_FB_FILTER_ULTRAPURE_2)) != 0U) {
        int coldRc = NuddcPacingColdPath(s, fb16_16, fb16_48, effectiveIirShiftK, filterMode);
        if (coldRc == 0) {
            return 0;
        }
        if (coldRc == 1) {
            goto update_telemetry;
        }
        goto steady_filter;
    }

    /* 1. Sanity Gate (+/-0.5% = +/-5000 ppm) */
    if (fb16_16 < s->FbMinValid16_16 || fb16_16 > s->FbMaxValid16_16) {
        s->RateDot16_48 = 0LL;
        s->FeedbackOutlierCount++;
        return 0;
    }

    /* Always push valid-range sample into 3-point history so Hampel gate & live switching stay warm */
    s->FbHist16_16[s->FbHistPos] = fb16_16;
    {
        uint8_t nextPos = (uint8_t)(s->FbHistPos + 1U);
        s->FbHistPos = (nextPos >= 3U) ? 0U : nextPos;
    }
    if (s->FbHistCount < 3U) {
        s->FbHistCount++;
    }

steady_filter:
    /* 3. Steady-state same-sign Auto-Recapture check (>244 ppm for 3 consecutive same-sign) */
    curRate16_16 = (uint32_t)((s->Rate16_48 + 0x80000000LL) >> 32);
    rateDev      = (fb16_16 >= curRate16_16)
                 ? (fb16_16 - curRate16_16)
                 : (curRate16_16 - fb16_16);

    if ((((rateDev > s->FbRecaptureThreshold16_16) ? 1U : 0U) |
         (uint32_t)s->ConsecutiveLargeDevCount) != 0U) {
        if (NuddcPacingOnLargeDevCold(
                s, fb16_16, fb16_48, curRate16_16, rateDev, effectiveIirShiftK) != 0) {
            goto update_telemetry;
        }
    }

    /* 4. Zero-bias Hampel 3-point spike gate (rejects single & bipolar SOF slips) */
    if (s->FbHistCount >= 3U) {
        uint32_t med = NuddcMedian3U32(
            s->FbHist16_16[0],
            s->FbHist16_16[1],
            s->FbHist16_16[2]
        );
        uint32_t dev = (fb16_16 >= med) ? (fb16_16 - med) : (med - fb16_16);
        if (dev > s->FbSpikeThreshold16_16) {
            s->RateDot16_48 = 0LL;
            s->FeedbackSpikeRejectedCount++;
            return 0;
        }
    }

    /*
     * 5. Dual-Stage Adaptive Crystal Lock (UltraPure mode with k > 0 ONLY):
     *    - Explicit raw bypass (effectiveIirShiftK == 0) never locks.
     *    - 1st-order FastMon (k_mon = 4, 2 integer ops) watches for clock steps.
     *    - 256 consecutive valid updates within <= 12 ppm lock to k_lock = min(k_track + 2, 8/6/5).
     *    - |FastMon - Rate| > 25 ppm unlocks immediately back to k_track; > 60 ppm snaps Stage1.
     */
    if (effectiveIirShiftK != 0U) {
        int64_t monDiff;
        int64_t absMonDiff;

        s->FastMon_16_48 += NuddcRoundShift64(
            fb16_48 - s->FastMon_16_48,
            NUDDC_FB_FASTMON_SHIFT_K
        );
        monDiff    = s->FastMon_16_48 - s->Rate16_48;
        absMonDiff = (monDiff >= 0) ? monDiff : -monDiff;

        if (absMonDiff > s->LockEscapeThresh16_48) {
            s->CrystalLocked      = 0U;
            s->CrystalStableCount = 0U;
            if (absMonDiff > s->LockSnapThresh16_48) {
                s->Stage1_16_48 = s->FastMon_16_48;
            }
        } else if (absMonDiff <= s->LockEnterThresh16_48) {
            if (s->CrystalLocked == 0U) {
                s->CrystalStableCount++;
                if (s->CrystalStableCount >= NUDDC_FB_CRYSTAL_LOCK_TICKS) {
                    s->CrystalLocked = 1U;
                }
            }
        } else if (s->CrystalLocked == 0U) {
            s->CrystalStableCount = 0U;
        }

        activeK = effectiveIirShiftK;
        if (s->CrystalLocked != 0U) {
            uint32_t maxLockK = NuddcPacingMaxLockShiftK(s->SampleRateHz);
            uint32_t lockK    = effectiveIirShiftK + 2U;
            if (lockK > maxLockK) {
                lockK = maxLockK;
            }
            if (lockK > activeK) {
                activeK = lockK;
            }
        }
        s->EffectiveActiveShiftK = (uint8_t)activeK;
    } else {
        NuddcPacingClearCrystalLock(s);
        s->EffectiveActiveShiftK = 0U;
        s->FastMon_16_48         = fb16_48;
        activeK                  = 0U;
    }

    /*
     * 6. Type-2 critically damped Alpha-Beta tracker (active ONLY when
     *    CrystalLocked in ULTRAPURE_2 with activeK >= 5):
     *      - Stage 1 (Stage1_16_48, RateDot16_48): exact critically damped
     *        k_alpha = (k_lock >= 8 ? 7 : (k_lock >= 6 ? 6 : k_lock)),
     *        k_beta = 2 * k_alpha + 2 (k_alpha=7 -> k_beta=16; k_alpha=6 -> k_beta=14),
     *        0 DIV, 0 FPU, |RateDot| <= 0.5 ppm/s (MaxRateDot16_48).
     *      - Stage 2 (Rate16_48): velocity-feedforward smoothing pole (k_alpha)
     *        preserving both zero steady-state ramp lag (Type-2) and -40 dB/dec
     *        2nd-order quantization beat ripple rejection.
     *    Unlocked / low-k / Legacy paths zero RateDot16_48 strictly (rdot == 0).
     */
    {
        uint32_t kStage = activeK;
        int64_t  pred1  = s->Stage1_16_48;
        int64_t  err1;
        int64_t  rdot   = 0LL;
        int64_t  pred2;

        if (s->CrystalLocked != 0U && activeK >= 5U) {
            int64_t cap = s->MaxRateDot16_48;
            kStage = (activeK >= 8U) ? 7U : ((activeK >= 6U) ? 6U : activeK);
            pred1 += s->RateDot16_48;
            err1   = fb16_48 - pred1;
            rdot   = s->RateDot16_48 + NuddcRoundShift64(err1, (kStage << 1) + 2U);
            if (rdot > cap) {
                rdot = cap;
            } else if (rdot < -cap) {
                rdot = -cap;
            }
        } else {
            err1 = fb16_48 - pred1;
        }
        s->RateDot16_48 = rdot;
        s->Stage1_16_48 = pred1 + NuddcRoundShift64(err1, kStage);
        pred2           = s->Rate16_48 + rdot;
        s->Rate16_48    = pred2 + NuddcRoundShift64(s->Stage1_16_48 - pred2, kStage);
        s->Rate32_32    = (uint64_t)((s->Rate16_48 + 0x8000LL) >> 16);
    }

update_telemetry:
    /* Update accepted-sample feedback telemetry */
    if (s->HasLastFeedback != 0U) {
        uint32_t delta = (fb16_16 >= s->FbLast16_16)
            ? (fb16_16 - s->FbLast16_16)
            : (s->FbLast16_16 - fb16_16);
        if (delta > s->FbJitterMaxDelta16_16) {
            s->FbJitterMaxDelta16_16 = delta;
        }
    }
    if (fb16_16 < s->FbMin16_16) {
        s->FbMin16_16 = fb16_16;
    }
    if (fb16_16 > s->FbMax16_16) {
        s->FbMax16_16 = fb16_16;
    }
    s->FbLast16_16   = fb16_16;
    s->HasLastFeedback = 1U;
    s->FeedbackValidCount++;

    return 1;
}
#if defined(_KERNEL_MODE) && defined(ALLOC_PRAGMA)
#pragma code_seg()
#endif

/* Convenience wrapper defaulting to UltraPure 2nd-order filter */
NUDDC_FORCEINLINE int NuddcPacingUpdateFeedback(
    NUDDC_PACING_STATE* s,
    uint32_t fb16_16,
    uint32_t effectiveIirShiftK)
{
    return NuddcPacingUpdateFeedbackEx(
        s,
        fb16_16,
        effectiveIirShiftK,
        NUDDC_FB_FILTER_ULTRAPURE_2
    );
}

/* 1st-order Delta-Sigma packet frame count for a single HS microframe */
NUDDC_FORCEINLINE uint32_t NuddcPacingNextPacketDeltaSigma(NUDDC_PACING_STATE* s)
{
    uint32_t n;

    s->PhaseAcc32_32 += s->Rate32_32;
    n = (uint32_t)(s->PhaseAcc32_32 >> 32);
    s->PhaseAcc32_32 &= 0xFFFFFFFFULL;

    if (n > s->MaxFramesPerMicroframe) {
        n = s->MaxFramesPerMicroframe;
    }
    return n;
}

/*
 * Populate per-microframe frame counts for an Isoch OUT URB of numPackets (8, 16, 32, 64, or 128).
 * Supports NUDDC_PACING_DELTA_SIGMA_1ST, NUDDC_PACING_SIMPLE_CHUNK, and
 * NUDDC_PACING_INFRA_BLK16 (exact 128-pkt centered single plateau; <128 falls through to DS1).
 * Returns total audio frames assigned across all packets in the URB.
 */
static __inline uint32_t NuddcPacingFillUrbPackets(
    NUDDC_PACING_STATE* s,
    uint32_t pacingMode,
    uint32_t numPackets,
    uint32_t* outPacketFrames)
{
    uint32_t i;
    uint32_t total = 0U;

    if (s == NULL || outPacketFrames == NULL || numPackets == 0U) {
        return 0U;
    }

    if (pacingMode == NUDDC_PACING_INFRA_BLK16 && numPackets == 128U) {
        uint64_t acc         = s->PhaseAcc32_32 + (s->Rate32_32 << 7);
        uint32_t totalTarget = (uint32_t)(acc >> 32);
        uint32_t maxF        = s->MaxFramesPerMicroframe;
        uint32_t base        = totalTarget >> 7;
        uint32_t M           = totalTarget & 127U;
        uint32_t start;
        uint32_t end;

        s->PhaseAcc32_32 = acc & 0xFFFFFFFFULL;

        if (base >= maxF) {
            base = maxF;
            M    = 0U;
        }
        start = (128U - M) >> 1;
        end   = start + M;

        /* i in [start, end) -> base + 1 frames, else base frames (0 mul, 0 div) */
        for (i = 0U; i < 128U; ++i) {
            uint32_t n = (i >= start && i < end) ? (base + 1U) : base;
            outPacketFrames[i] = n;
            total += n;
        }
        return total;
    }

    if (pacingMode == NUDDC_PACING_SIMPLE_CHUNK) {
        uint64_t acc = s->PhaseAcc32_32 + (s->Rate32_32 * (uint64_t)numPackets);
        uint32_t totalTarget = (uint32_t)(acc >> 32);
        uint32_t base;
        uint32_t rem;
        uint32_t extra;

        s->PhaseAcc32_32 = acc & 0xFFFFFFFFULL;

        base = totalTarget / numPackets;
        rem  = totalTarget % numPackets;

        if (base >= s->MaxFramesPerMicroframe) {
            base = s->MaxFramesPerMicroframe;
            rem  = 0U;
        }

        for (i = 0U; i < numPackets; ++i) {
            outPacketFrames[i] = base;
        }

        /* Concentrate remainder at the tail packet(s) while honoring hardware ceiling */
        extra = rem;
        for (i = numPackets; i > 0U && extra > 0U; --i) {
            uint32_t idx  = i - 1U;
            uint32_t room = s->MaxFramesPerMicroframe - outPacketFrames[idx];
            uint32_t add  = (extra < room) ? extra : room;
            outPacketFrames[idx] += add;
            extra -= add;
        }

        for (i = 0U; i < numPackets; ++i) {
            total += outPacketFrames[i];
        }
        return total;
    }

    /* Default: NUDDC_PACING_DELTA_SIGMA_1ST (register-hoisted accumulator loop) */
    {
        uint64_t acc  = s->PhaseAcc32_32;
        uint64_t rate = s->Rate32_32;
        uint32_t maxF = s->MaxFramesPerMicroframe;

        for (i = 0U; i < numPackets; ++i) {
            uint32_t n;
            acc += rate;
            n    = (uint32_t)(acc >> 32);
            acc &= 0xFFFFFFFFULL;
            if (n > maxF) {
                n = maxF;
            }
            outPacketFrames[i] = n;
            total += n;
        }
        s->PhaseAcc32_32 = acc;
    }
    return total;
}

/* =========================================================================
 * Persisted Kernel Tuning Blob V1 (Atomic REG_BINARY in PLUGPLAY_REGKEY_DEVICE)
 * Pure C pack/unpack + FNV-1a integrity verification (shared with unit tests).
 * TelemetryMode (0 = Silent) and DebugEp0PollMs (0) are intentionally excluded
 * and ALWAYS forced to 0 on boot so a device never boots stuck in telemetry mode.
 * ========================================================================= */

#define NUDDC_PERSIST_MAGIC   0x5444554EU /* 'NUDT' */
#define NUDDC_PERSIST_VERSION 1U

typedef struct _NUDDC_PERSISTED_TUNING_V1 {
    uint32_t Magic;                /* NUDDC_PERSIST_MAGIC */
    uint16_t Version;              /* NUDDC_PERSIST_VERSION (1) */
    uint16_t SizeBytes;            /* sizeof(NUDDC_PERSISTED_TUNING_V1) */
    uint32_t ChecksumFnv1a;        /* FNV-1a 32-bit over payload bytes [12 .. SizeBytes-1] */
    uint32_t UrbMs;
    uint32_t UrbQueueCount;
    uint32_t PacingMode;
    uint32_t FeedbackCaptureFrames;
    uint32_t FeedbackIirShiftK;
    uint32_t StartMode;
    uint32_t StartMarginFrames;
    uint32_t TargetAsioCpuIndex;
    uint32_t ZeroCopyMode;
    uint32_t FbUrbMs;
    uint32_t FbPhaseAlign;
    uint32_t FeedbackFilterMode;
    uint32_t AsioSimdMode;
    uint16_t RateChangePrerollMs;  /* Unclamped RequestedPrerollMs (0..500) */
    uint16_t ExtFlags;             /* Persistent request bits (& NUDDC_EXT_REQ_PERSIST_MASK) */
} NUDDC_PERSISTED_TUNING_V1;

NUDDC_STATIC_ASSERT(sizeof(NUDDC_PERSISTED_TUNING_V1) == 68, "NUDDC_PERSISTED_TUNING_V1 must be 68B");

NUDDC_FORCEINLINE uint32_t NuddcPersistFnv1a32(const uint8_t* data, uint32_t len)
{
    uint32_t h = 2166136261U;
    uint32_t i;
    for (i = 0U; i < len; ++i) {
        h ^= (uint32_t)data[i];
        h *= 16777619U;
    }
    return h;
}

NUDDC_FORCEINLINE void NuddcTuningPackPersistedV1(
    const NUDDC_TUNING_PARAMS* src,
    uint16_t requestedPrerollMs,
    NUDDC_PERSISTED_TUNING_V1* outBlob)
{
    uint16_t preroll;
    const uint8_t* raw;

    if (src == NULL || outBlob == NULL) {
        return;
    }

    preroll = (requestedPrerollMs > NUDDC_MAX_PREROLL_MS)
            ? (uint16_t)NUDDC_MAX_PREROLL_MS
            : requestedPrerollMs;

    outBlob->Magic                 = NUDDC_PERSIST_MAGIC;
    outBlob->Version               = (uint16_t)NUDDC_PERSIST_VERSION;
    outBlob->SizeBytes             = (uint16_t)sizeof(NUDDC_PERSISTED_TUNING_V1);
    outBlob->ChecksumFnv1a         = 0U;
    outBlob->UrbMs                 = src->UrbMs;
    outBlob->UrbQueueCount         = src->UrbQueueCount;
    outBlob->PacingMode            = src->PacingMode;
    outBlob->FeedbackCaptureFrames = src->FeedbackCaptureFrames;
    outBlob->FeedbackIirShiftK     = src->FeedbackIirShiftK;
    outBlob->StartMode             = src->StartMode;
    outBlob->StartMarginFrames     = src->StartMarginFrames;
    outBlob->TargetAsioCpuIndex    = src->TargetAsioCpuIndex;
    outBlob->ZeroCopyMode          = (src->ZeroCopyMode != 0U) ? 1U : 0U;
    outBlob->FbUrbMs               = src->FbUrbMs;
    outBlob->FbPhaseAlign          = (src->FbPhaseAlign != 0U) ? 1U : 0U;
    outBlob->FeedbackFilterMode    = src->FeedbackFilterMode;
    outBlob->AsioSimdMode          = src->AsioSimdMode;
    outBlob->RateChangePrerollMs   = preroll;
    outBlob->ExtFlags              = (uint16_t)(src->ExtFlags & NUDDC_EXT_REQ_PERSIST_MASK);

    raw = (const uint8_t*)outBlob;
    outBlob->ChecksumFnv1a = NuddcPersistFnv1a32(
        raw + 12U,
        (uint32_t)(sizeof(NUDDC_PERSISTED_TUNING_V1) - 12U)
    );
}

NUDDC_FORCEINLINE int NuddcTuningUnpackPersistedV1(
    const void* blobBuf,
    uint32_t blobBytes,
    uint32_t sampleRateHz,
    NUDDC_TUNING_PARAMS* outTuning,
    uint16_t* outRequestedPrerollMs)
{
    const NUDDC_PERSISTED_TUNING_V1* blob;
    const uint8_t* raw;
    uint32_t expectedHash;
    uint16_t preroll;

    if (blobBuf == NULL || outTuning == NULL || outRequestedPrerollMs == NULL ||
        blobBytes != (uint32_t)sizeof(NUDDC_PERSISTED_TUNING_V1)) {
        return 0;
    }

    blob = (const NUDDC_PERSISTED_TUNING_V1*)blobBuf;
    if (blob->Magic != NUDDC_PERSIST_MAGIC ||
        blob->Version != (uint16_t)NUDDC_PERSIST_VERSION ||
        blob->SizeBytes != (uint16_t)sizeof(NUDDC_PERSISTED_TUNING_V1)) {
        return 0;
    }

    raw = (const uint8_t*)blob;
    expectedHash = NuddcPersistFnv1a32(
        raw + 12U,
        (uint32_t)(sizeof(NUDDC_PERSISTED_TUNING_V1) - 12U)
    );
    if (blob->ChecksumFnv1a != expectedHash) {
        return 0;
    }

    preroll = (blob->RateChangePrerollMs > NUDDC_MAX_PREROLL_MS)
            ? (uint16_t)NUDDC_MAX_PREROLL_MS
            : blob->RateChangePrerollMs;

    outTuning->UrbMs                 = blob->UrbMs;
    outTuning->UrbQueueCount         = blob->UrbQueueCount;
    outTuning->PacingMode            = blob->PacingMode;
    outTuning->FeedbackCaptureFrames = blob->FeedbackCaptureFrames;
    outTuning->FeedbackIirShiftK     = blob->FeedbackIirShiftK;
    outTuning->StartMode             = blob->StartMode;
    outTuning->StartMarginFrames     = blob->StartMarginFrames;
    outTuning->DebugEp0PollMs        = 0U; /* Always silent on boot */
    outTuning->TargetAsioCpuIndex    = blob->TargetAsioCpuIndex;
    outTuning->ZeroCopyMode          = (blob->ZeroCopyMode != 0U) ? 1U : 0U;
    outTuning->FbUrbMs               = blob->FbUrbMs;
    outTuning->FbPhaseAlign          = (blob->FbPhaseAlign != 0U) ? 1U : 0U;
    outTuning->FeedbackFilterMode    = blob->FeedbackFilterMode;
    outTuning->AsioSimdMode          = blob->AsioSimdMode;
    outTuning->TelemetryMode         = NUDDC_TELEM_SILENT; /* Always silent on boot */
    /* Generation 2 signals SET_FORMAT/KsStart that persisted user tuning is active */
    outTuning->TuningGeneration      = 2U;
    outTuning->RateChangePrerollMs   = preroll;
    outTuning->ExtFlags              = (uint16_t)(blob->ExtFlags & NUDDC_EXT_REQ_PERSIST_MASK);
    outTuning->EffectiveUrbMs        = 0U;
    outTuning->EffectiveQueueCount   = 0U;
    outTuning->EffectiveIirShiftK    = 0U;
    outTuning->EffectiveFbUrbMs      = 0U;
    outTuning->ClampedFlags          = 0U;

    NuddcTuningApplyClamp(outTuning, sampleRateHz);
    *outRequestedPrerollMs = preroll;
    return 1;
}

#ifdef __cplusplus
}
#endif
