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
#define NUDDC_MAX_FRAMES_PER_UFRAME_HW     97U   /* 776 B / 8 B = 97 frames/uFrame */
#define NUDDC_FB_OUTLIER_DIVISOR           200U  /* +/-0.5% (+/-5000 ppm) sanity band */
#define NUDDC_FB_RECAPTURE_CONSEC_LIMIT    3U    /* 3 consecutive same-sign >244ppm deviations trigger recapture */
#define NUDDC_PHASE_ACC_MIDTREAD_INIT      0x80000000ULL /* 0.5 sample mid-tread center */
#define NUDDC_PACING_RATE_CACHE_SLOTS      10U   /* 10 standard PCM rates: 44.1..768 kHz */
#define NUDDC_PACING_FAMILY_COUNT          2U    /* 2 clock families: 0=44.1x, 1=48x */
#define NUDDC_FB_DEFAULT_INTERVAL_MS       16U   /* Default 62.5 Hz deduplicated FB interval */

/* A1: Dual-Stage Adaptive Crystal Lock + P5a/b/c pacing constants */
#define NUDDC_FB_FASTMON_SHIFT_K           4U    /* 1st-order FastMon shift (alpha = 1/16) */
#define NUDDC_FB_CRYSTAL_LOCK_TICKS        256U  /* Consecutive <=12ppm updates (~4.1s @ 16ms) to lock */
#define NUDDC_FB_LOCK_ENTER_PPM            12U   /* |FastMon - Rate| <= 12 ppm stability band (2x hysteresis below 25 ppm) */
#define NUDDC_FB_LOCK_ESCAPE_PPM           25U   /* |FastMon - Rate| > 25 ppm instant unlock */
#define NUDDC_FB_LOCK_SNAP_PPM             60U   /* |FastMon - Rate| > 60 ppm Stage1 = FastMon snap */
#define NUDDC_FB_SEED_VERIFY_PPM           45U   /* P5a: PpmCache seed verification tolerance */
#define NUDDC_FB_CAPTURE_GLITCH_PPM        100U  /* P5b: Sample #0 startup glitch discard threshold */

typedef struct _NUDDC_PACING_STATE {
    uint32_t SampleRateHz;
    uint32_t MaxFramesPerMicroframe;    /* Hardware ceiling (real HW: 97) */
    uint32_t Nominal16_16;              /* Nominal samples/uFrame in 16.16 */
    uint32_t FbMinValid16_16;           /* Nominal - 0.5% */
    uint32_t FbMaxValid16_16;           /* Nominal + 0.5% */
    uint32_t FbSpikeThreshold16_16;     /* Nominal16_16 >> 14 (~61 ppm Hampel gate) */
    uint32_t FbRecaptureThreshold16_16; /* Nominal16_16 >> 12 (~244 ppm Auto-Recapture) */
    uint64_t Rate32_32;                 /* Current smoothed samples/uFrame in 32.32 */
    uint64_t PhaseAcc32_32;             /* Fractional phase accumulator (lower 32 bits retained) */
    /* Q16.48 pure 64-bit integer critically damped 2nd-order cascade & S1-A Type-2 Alpha-Beta state */
    int64_t  Stage1_16_48;
    int64_t  Rate16_48;
    int64_t  RateDot16_48;              /* S1-A: Velocity per FB update step in Q16.48 */
    int64_t  MaxRateDot16_48;           /* S1-A: Precomputed 0.5 ppm/s velocity cap per FB tick */
    /* A1: Dual-Stage Adaptive Crystal Lock & P5a/b/c precomputed Q16.48 state */
    int64_t  FastMon_16_48;             /* Lightweight 1st-order FastMon (k_mon = 4) */
    int64_t  SeedRate16_48;             /* Cached seed value under P5a 2-sample verification */
    int64_t  LockEnterThresh16_48;      /* 12 ppm in Q16.48 */
    int64_t  LockEscapeThresh16_48;     /* 25 ppm in Q16.48 */
    int64_t  LockSnapThresh16_48;       /* 60 ppm in Q16.48 */
    int64_t  SeedVerifyThresh16_48;     /* 45 ppm in Q16.48 */
    int64_t  CaptureGlitchThresh16_48;  /* 100 ppm in Q16.48 */
    uint64_t CaptureSum16_16;           /* P5b: Equal-weight arithmetic mean accumulator */
    /* 3-point history for zero-bias Hampel spike gate */
    uint32_t FbHist16_16[3];
    uint8_t  FbHistCount;               /* 0..3 valid samples in history */
    uint8_t  FbHistPos;                 /* Next circular write index (0..2) */
    uint8_t  ConsecutiveLargeDevCount;  /* Consecutive same-sign >244 ppm deviations */
    uint8_t  FirstFeedbackApplied;      /* 1 once initial feedback preload has occurred */
    uint32_t CaptureRemaining;          /* Remaining capture-phase feedback updates */
    uint32_t CaptureFramesConfig;       /* Saved capture count for Auto-Recapture */
    uint16_t CrystalStableCount;        /* Consecutive valid updates with |FastMon-Rate| <= 12ppm */
    uint8_t  CrystalLocked;             /* 1 while Dual-Stage Crystal Lock (k_lock) is active */
    uint8_t  EffectiveActiveShiftK;     /* Last applied IIR shift K (k_track or k_lock) */
    uint8_t  CaptureCount;              /* P5b: Count of samples accumulated in CaptureSum16_16 */
    uint8_t  CaptureGlitchGuarded;      /* P5b: 1 once sample #0 glitch check ran for this capture */
    uint8_t  SeedVerifyPending;         /* P5a: 1 while verifying PpmCache seed on first 2 updates */
    uint8_t  SeedVerifyRemaining;       /* P5a: Remaining verification samples (2..0) */
    uint8_t  SeedDeviateCount;          /* P5a: Count of verification samples deviating >45ppm */
    int8_t   SeedDeviateSign;           /* P5a: Sign (+1/-1) of first seed deviation */
    uint8_t  SeedRejected;              /* P5a: 1 when stale PpmCache seed was rejected (clear cache) */
    int8_t   LargeDevSign;              /* P5c: Sign (+1/-1) of active >244ppm deviation streak */
    uint8_t  HasLastFeedback;           /* 1 once at least one valid feedback received in interval */
    uint8_t  Reserved0[3];
    /* Feedback telemetry */
    uint64_t FeedbackValidCount;
    uint32_t FeedbackInvalidCount;
    uint32_t FeedbackOutlierCount;
    uint32_t FeedbackSpikeRejectedCount;
    uint32_t FbMin16_16;
    uint32_t FbMax16_16;
    uint32_t FbLast16_16;
    uint32_t FbJitterMaxDelta16_16;
} NUDDC_PACING_STATE, *PNUDDC_PACING_STATE;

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

/* Symmetric round-to-nearest arithmetic right shift (eliminates -infinity bias) */
NUDDC_NOINLINE_KM int64_t NuddcRoundShift64(int64_t diff, uint32_t shiftK)
{
    int64_t half;

    if (shiftK == 0U) {
        return diff;
    }
    half = 1LL << (shiftK - 1U);
    if (diff >= 0) {
        return (diff + half) >> shiftK;
    }
    return -(((-diff) + half) >> shiftK);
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

/* Branch-minimal 3-point median for uint32_t Hampel spike gate */
NUDDC_FORCEINLINE uint32_t NuddcMedian3U32(uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t hi = (a > b) ? a : b;
    uint32_t lo = (a > b) ? b : a;
    if (c > hi) {
        return hi;
    }
    return (c > lo) ? c : lo;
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
    switch (urbMs) {
    case 1U:  return 0U;
    case 2U:  return 1U;
    case 4U:  return 2U;
    case 8U:  return 3U;
    case 16U: return 4U;
    default:  return 1U;
    }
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
    switch (fbUrbMs) {
    case 4U:  return 0U;
    case 8U:  return 1U;
    case 16U: return 2U;
    default:  return 2U;
    }
}

#if defined(_KERNEL_MODE) && defined(ALLOC_PRAGMA)
#pragma code_seg("PAGE")
#endif

/*
 * Apply rate-adaptive safety clamping:
 *   - 44.1..192 kHz:   UrbMs <= 16 (default 8), Queue <= 6, FbUrbMs <= 16 (auto 16), K <= 7
 *   - 352.8 / 384 kHz: UrbMs <= 4, Queue <= 4, FbUrbMs <= 16 (auto 16),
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
                          : NUDDC_SIMD_SSE2;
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
        maxUrbMs   = 4U;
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

    /* H8(c): Infra-Pace Blk16 requires exact 128-pkt (16 ms) OUT URB; <16 ms falls back to Delta-Sigma 1st */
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
 * Exact worst-case WaveRT event-notification beat-lateness for power-of-2 urbMs:
 *   lateness = urbMs - gcd(periodMs, urbMs)
 * For Push / single-notification modes (notificationCount < 2), lateness is 0.
 * Zero division: for power-of-2 urbMs, gcd(periodMs, urbMs) == min(urbMs, lowestSetBit(periodMs)).
 */
static __inline uint32_t NuddcCalcWasapiLatenessMs(
    uint32_t periodMs,
    uint32_t notificationCount,
    uint32_t urbMs)
{
    uint32_t lsb;
    uint32_t g;

    if (notificationCount < 2U || periodMs == 0U || urbMs <= 1U) {
        return 0U;
    }
    lsb = periodMs & (~periodMs + 1U);
    g   = (lsb < urbMs) ? lsb : urbMs;
    return urbMs - g;
}

/*
 * Shared WaveRT maximum safe (inFlight + beatLateness) ceiling used identically by
 * NuddcTuningApplyClampForWasapiEx and NuddcCalcPoolGeometry:
 *   - periodMs >= 20 ms: reserves >= 20% (& >= 4 ms) render margin
 *   - periodMs <  20 ms: reserves >= 25% render margin (Shared 10 ms -> 7 ms, Exclusive 8 ms -> 6 ms)
 *   - Floored at NUDDC_MIN_QUEUE_COUNT (2 ms = 1 ms x Q2) for 3 ms RAW streams
 */
static __inline uint32_t NuddcCalcWasapiMaxSafeInFlightMs(
    uint32_t periodMs)
{
    uint32_t maxSafe;

    if (periodMs >= 20U) {
        maxSafe = periodMs - (periodMs / 5U);
    } else {
        maxSafe = (periodMs * 3U) / 4U;
    }
    if (maxSafe < NUDDC_MIN_QUEUE_COUNT) {
        maxSafe = NUDDC_MIN_QUEUE_COUNT;
    }
    return maxSafe;
}

/*
 * WaveRT-aware dynamic in-flight URB clamp with exact periodic beat-lateness guard:
 * prevents reading unwritten half-buffers or DMA-overwrite races on both exact-divisor
 * and non-multiple WaveRT periods (e.g. 17 ms, 25 ms, 33 ms, 50 ms):
 *   - Shared 10 ms (notif=2, isPacketMode=1): 2ms x 3 (lateness=0, margin=4ms), Preroll=0
 *   - RAW     3 ms (notif=2):                 1ms x 2 (lateness=0, margin=1ms), Preroll=0
 *   - Excl    8 ms (notif=2, isPacketMode=0): 2ms x 3 (lateness=0, margin=2ms), Preroll<=16ms
 *   - Excl   16 ms (notif=2, isPacketMode=0): 4ms x 3 (lateness=0, margin=4ms), Preroll<=32ms
 *   - Excl   24 ms (notif=2, isPacketMode=0): 8ms x 2 (lateness=0, margin=8ms), Preroll<=200ms
 *   - Excl   25 ms (notif=2, isPacketMode=0): 4ms x 3 (lateness=3, margin=10ms, avoids 8ms 2ms-margin)
 *   - Excl   33 ms (notif=2, isPacketMode=0): 8ms x 2 (lateness=7, margin=10ms, avoids Q3 2ms-margin)
 *   - Excl   48 ms (notif=2, isPacketMode=0): 16ms x 2 (lateness=0, margin=16ms, 62.5Hz)
 *
 * isPacketMode:
 *   - 0U: Non-packet WaveRT stream (WASAPI Exclusive Event-Driven or Push)
 *   - 1U: Packet-based WaveRT stream (WASAPI Shared via SetWritePacket -> force Preroll=0)
 *   - 2U: Legacy auto-detect (conservative: treat notif>=2 && periodMs<20 as Shared)
 */
static __inline void NuddcTuningApplyClampForWasapiEx(
    NUDDC_TUNING_PARAMS* p,
    uint32_t sampleRateHz,
    uint32_t waveRtBufferFrames,
    uint32_t notificationCount,
    uint32_t isPacketMode)
{
    uint32_t periodFrames;
    uint32_t periodMs;
    uint32_t maxSafeInFlightMs;
    uint32_t effUrb;
    uint32_t effQueue;
    uint32_t origEffUrb;
    uint32_t origEffQueue;
    uint32_t lateness;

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

    periodMs          = (uint32_t)(((uint64_t)periodFrames * 1000ULL) / (uint64_t)sampleRateHz);
    maxSafeInFlightMs = NuddcCalcWasapiMaxSafeInFlightMs(periodMs);

    effUrb       = p->EffectiveUrbMs;
    effQueue     = p->EffectiveQueueCount;
    origEffUrb   = effUrb;
    origEffQueue = effQueue;

    /* Preserve larger URB granularity where possible while accounting for exact beat lateness */
    while (effUrb > NUDDC_MIN_URB_MS) {
        lateness = NuddcCalcWasapiLatenessMs(periodMs, notificationCount, effUrb);
        if ((effUrb * NUDDC_MIN_QUEUE_COUNT) + lateness <= maxSafeInFlightMs) {
            break;
        }
        effUrb >>= 1;
    }
    lateness = NuddcCalcWasapiLatenessMs(periodMs, notificationCount, effUrb);
    while (effQueue > NUDDC_MIN_QUEUE_COUNT &&
           ((effUrb * effQueue) + lateness) > maxSafeInFlightMs) {
        effQueue--;
    }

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

    /* H8(c): Re-check Infra-Pace Blk16 fallback after WaveRT URB clamping */
    if (p->PacingMode == NUDDC_PACING_INFRA_BLK16 && p->EffectiveUrbMs < 16U) {
        p->ClampedFlags |= NUDDC_CLAMP_PACING_MODE;
    }

    /*
     * Enforce WASAPI RateChangePrerollMs safety:
     *   - WASAPI Shared Packet-based (isPacketMode==1) or short RAW (<8 ms) or legacy auto (<20 ms):
     *     force 0 ms so audiodg.exe is never starved of packet notification events.
     *   - WASAPI Exclusive Event-Driven 8..19 ms (isPacketMode==0): cap to 2 * periodMs
     *     (8 ms -> up to 16 ms, 16 ms -> up to 32 ms) so DAC PLL locks click-free on rate change
     *     without approaching client event timeouts.
     *   - WASAPI Exclusive >= 20 ms or Push/single-notif: cap to <= 200 ms.
     */
    {
        uint32_t maxWasapiPrerollMs;
        if (isPacketMode == 1U ||
            (notificationCount >= 2U && periodMs < 8U) ||
            (isPacketMode >= 2U && notificationCount >= 2U && periodMs < 20U)) {
            maxWasapiPrerollMs = 0U;
        } else if (notificationCount >= 2U && periodMs < 20U) {
            maxWasapiPrerollMs = periodMs * 2U;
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
    NuddcTuningApplyClampForWasapiEx(p, sampleRateHz, waveRtBufferFrames, notificationCount, 2U);
}

/*
 * H8(a): Flag NUDDC_CLAMP_ZERO_COPY when ZeroCopyMode is requested on a non-32-bit
 * packed WASAPI stream (16-bit = 4 B/frame, 24-bit packed = 6 B/frame) that must
 * expand PCM into DmaBuf instead of issuing Partial-MDL Zero-Copy DMA.
 */
static __inline void NuddcTuningApplyZeroCopyStrideClamp(
    NUDDC_TUNING_PARAMS* p,
    uint8_t frameStrideBytes)
{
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
 * H8(d): When Sparse 1-pkt FB IN is actively running on the wire (16 ms stride),
 * report EffectiveFbUrbMs = 16U and set NUDDC_CLAMP_FB_URB_MS if the caller
 * explicitly requested a shorter contiguous FB length (4 or 8 ms).
 */
static __inline void NuddcTuningApplySparseFbEffective(
    NUDDC_TUNING_PARAMS* p,
    uint8_t fbSparseActive)
{
    if (p == NULL || fbSparseActive == 0U) {
        return;
    }
    p->EffectiveFbUrbMs = 16U;
    if (p->FbUrbMs != NUDDC_FB_URB_MS_AUTO && p->FbUrbMs != 16U) {
        p->ClampedFlags |= NUDDC_CLAMP_FB_URB_MS;
    }
}

/* Ultra-Quiet optimal defaults (H7: requested base values stay invariant across all rates;
 * NuddcTuningApplyClamp dynamically computes rate-safe EffectiveUrbMs / EffectiveIirShiftK) */
static __inline void NuddcTuningInitDefaults(NUDDC_TUNING_PARAMS* out, uint32_t sampleRateHz)
{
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
    out->AsioSimdMode        = NUDDC_SIMD_SSE2;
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
 *   - 44.1/48k buf=1024 -> 32768 (256 KB = 64 pages < 96 Raptor Lake L1 dTLB entries = 0% miss, fits live 8x)
 *   - 352.8/384k buf=1024 -> 32768 (4 ms x Q4 + 8x)
 *   - All buf >= 2048 (2048/3072/3528/4096/6144/7056/8192) -> 65536 (full live-Batch headroom)
 */
static __inline uint32_t NuddcCalcCompactAsioRingCap(
    uint32_t rateHz,
    uint32_t asioBufFrames,
    uint32_t batchMult)
{
    uint32_t effBatch       = (batchMult >= 1U && batchMult <= 8U) ? batchMult : 1U;
    uint32_t liveBatch      = (effBatch < 8U) ? 8U : effBatch;
    uint32_t maxUrbMs       = (rateHz >= 705600U) ? 1U : (rateHz >= 352800U) ? 4U : 16U;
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

    while (cap < minNeeded && cap < NUDDC_RING_CAPACITY_FRAMES) {
        cap <<= 1;
    }
    if (cap > NUDDC_RING_CAPACITY_FRAMES) {
        cap = NUDDC_RING_CAPACITY_FRAMES;
    }
    return cap;
}

/*
 * S1-A: Precompute 0.5 ppm/s velocity cap in Q16.48 per fbIntervalMs tick:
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
 * S1-A: Cross-Rate Unified 44.1x / 48x PPM Cache scaling (PASSIVE_LEVEL / PAGE).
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
    /* P5a: Arm 2-sample verification against stale PpmCache seed (>45 ppm rejects & recaptures) */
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
 * S3-A: Pure-integer 0-DIV C1 cubic smoothstep stop-fade helpers (Q2.30).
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
    s->RateDot16_48             = 0LL;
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
    s->CrystalLocked            = 0U;
    s->CrystalStableCount       = 0U;
    s->EffectiveActiveShiftK    = (uint8_t)effectiveIirShiftK;
    if (resetHist != 0U) {
        s->FbHist16_16[0] = fb16_16;
        s->FbHistCount    = 1U;
        s->FbHistPos      = 1U;
    }
}

/* Cold startup helper: P5b equal-weight arithmetic mean Capture + sample #0 glitch guard */
NUDDC_NOINLINE_KM void NuddcPacingCaptureStep(
    NUDDC_PACING_STATE* s,
    uint32_t fb16_16,
    int64_t fb16_48,
    uint32_t effectiveIirShiftK)
{
    if (s->FirstFeedbackApplied == 0U || s->CaptureCount == 0U) {
        s->CaptureSum16_16      = (uint64_t)fb16_16;
        s->CaptureCount         = 1U;
        s->CaptureGlitchGuarded = 0U;
        s->Stage1_16_48         = fb16_48;
        s->Rate16_48            = fb16_48;
        s->FastMon_16_48        = fb16_48;
        s->FirstFeedbackApplied = 1U;
    } else {
        if (s->CaptureCount == 1U && s->CaptureGlitchGuarded == 0U) {
            int64_t prev0_16_48 = (int64_t)(s->CaptureSum16_16 << 32);
            int64_t diff0       = fb16_48 - prev0_16_48;
            int64_t absDiff0    = (diff0 >= 0) ? diff0 : -diff0;
            s->CaptureGlitchGuarded = 1U;
            if (absDiff0 > s->CaptureGlitchThresh16_48) {
                /* Discard partial-SOF startup glitch sample #0 with zero residue */
                s->CaptureSum16_16 = (uint64_t)fb16_16;
                s->CaptureCount    = 1U;
                s->FbHist16_16[0]  = fb16_16;
                s->FbHistCount     = 1U;
                s->FbHistPos       = 1U;
            } else {
                s->CaptureSum16_16 += (uint64_t)fb16_16;
                s->CaptureCount++;
            }
        } else {
            s->CaptureSum16_16 += (uint64_t)fb16_16;
            s->CaptureCount++;
        }

        {
            uint64_t cnt      = (uint64_t)s->CaptureCount;
            uint64_t q        = s->CaptureSum16_16 / cnt;
            uint64_t r        = s->CaptureSum16_16 % cnt;
            int64_t  mean16_48 = (int64_t)((q << 32) + (((r << 32) + (cnt / 2ULL)) / cnt));
            s->Stage1_16_48   = mean16_48;
            s->Rate16_48      = mean16_48;
            s->FastMon_16_48  = mean16_48;
        }
    }
    s->Rate32_32                = (uint64_t)((s->Rate16_48 + 0x8000LL) >> 16);
    s->RateDot16_48             = 0LL;
    s->CaptureRemaining--;
    s->ConsecutiveLargeDevCount = 0U;
    s->LargeDevSign             = 0;
    s->CrystalLocked            = 0U;
    s->CrystalStableCount       = 0U;
    s->EffectiveActiveShiftK    = (uint8_t)effectiveIirShiftK;
}

/*
 * Two-stage Capture + Q16.48 Feedback filter (pure 64-bit integer, zero FPU).
 * - P5a: 2-sample PpmCache seed verification (>45 ppm same-sign rejects stale seed in 32 ms).
 * - P5b: Equal-weight arithmetic mean during Capture + sample #0 (>100 ppm) glitch discard.
 * - P5c: Same-sign 3-consecutive (>244 ppm) Auto-Recapture (immune to alternating bipolar spikes).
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
static __inline int NuddcPacingUpdateFeedbackEx(
    NUDDC_PACING_STATE* s,
    uint32_t fb16_16,
    uint32_t effectiveIirShiftK,
    uint32_t filterMode)
{
    int64_t  fb16_48;
    uint32_t curRate16_16;
    uint32_t rateDev;
    int8_t   devSign;
    uint8_t  seedRejectedNow = 0U;

    if (s == NULL) {
        return 0;
    }

    /* 1. Sanity Gate (+/-0.5% = +/-5000 ppm) */
    if (fb16_16 < s->FbMinValid16_16 || fb16_16 > s->FbMaxValid16_16) {
        s->RateDot16_48 = 0LL;
        s->FeedbackOutlierCount++;
        return 0;
    }

    if (effectiveIirShiftK > NUDDC_MAX_IIR_SHIFT_K) {
        effectiveIirShiftK = NUDDC_MAX_IIR_SHIFT_K;
    }

    fb16_48 = ((int64_t)(uint64_t)fb16_16) << 32;

    /* Always push valid-range sample into 3-point history so Hampel gate & live switching stay warm */
    s->FbHist16_16[s->FbHistPos] = fb16_16;
    {
        uint8_t nextPos = (uint8_t)(s->FbHistPos + 1U);
        s->FbHistPos = (nextPos >= 3U) ? 0U : nextPos;
    }
    if (s->FbHistCount < 3U) {
        s->FbHistCount++;
    }

    /* 1b. P5a: Verify PpmCache seed on first 2 valid-range updates (32 ms stale-seed recovery) */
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
            /* Stale PpmCache seed confirmed: invalidate cache, snap to fb16_48 & reset Capture */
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

    if (seedRejectedNow != 0U) {
        /* Already snapped & re-entered Capture above; proceed to accepted telemetry */
    } else if (s->CaptureRemaining > 0U) {
        /* 2. P5b: Equal-weight arithmetic mean Capture + sample #0 (>100 ppm) startup glitch guard */
        NuddcPacingCaptureStep(s, fb16_16, fb16_48, effectiveIirShiftK);
    } else if (filterMode == NUDDC_FB_FILTER_ULTRAPURE_2) {
        /* 3. P5c: Steady-state same-sign Auto-Recapture check (>244 ppm for 3 consecutive same-sign) */
        curRate16_16 = (uint32_t)((s->Rate16_48 + 0x80000000LL) >> 32);
        if (fb16_16 >= curRate16_16) {
            rateDev = fb16_16 - curRate16_16;
            devSign = (int8_t)1;
        } else {
            rateDev = curRate16_16 - fb16_16;
            devSign = (int8_t)(-1);
        }

        if (rateDev > s->FbRecaptureThreshold16_16) {
            if (s->ConsecutiveLargeDevCount == 0U || s->LargeDevSign == devSign) {
                if (s->ConsecutiveLargeDevCount < NUDDC_FB_RECAPTURE_CONSEC_LIMIT) {
                    s->ConsecutiveLargeDevCount++;
                }
            } else {
                /* Opposite-sign bipolar spike: reset streak to 1 instead of triggering recapture */
                s->ConsecutiveLargeDevCount = 1U;
            }
            s->LargeDevSign = devSign;
        } else {
            s->ConsecutiveLargeDevCount = 0U;
            s->LargeDevSign             = 0;
        }

        if (s->ConsecutiveLargeDevCount >= NUDDC_FB_RECAPTURE_CONSEC_LIMIT) {
            /* Real clock step detected (e.g. external 10 MHz reference switch): re-capture */
            NuddcPacingSnapAndRecapture(s, fb16_16, fb16_48, effectiveIirShiftK, 0U);
        } else {
            uint32_t activeK;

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
            if (effectiveIirShiftK > 0U) {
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
                } else {
                    if (s->CrystalLocked == 0U) {
                        s->CrystalStableCount = 0U;
                    }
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
                s->CrystalLocked         = 0U;
                s->CrystalStableCount    = 0U;
                s->EffectiveActiveShiftK = 0U;
                s->FastMon_16_48         = fb16_48;
                activeK                  = 0U;
            }

            /*
             * 6. S1-A: Type-2 critically damped Alpha-Beta tracker (active ONLY when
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
        }
    } else {
        /* Legacy 1st-order symmetric-rounded IIR (Dual-Stage Crystal Lock & Type-2 strictly disabled) */
        s->Rate16_48               += NuddcRoundShift64(fb16_48 - s->Rate16_48, effectiveIirShiftK);
        s->Stage1_16_48             = s->Rate16_48;
        s->RateDot16_48             = 0LL;
        s->FastMon_16_48            = s->Rate16_48;
        s->Rate32_32                = (uint64_t)((s->Rate16_48 + 0x8000LL) >> 16);
        s->ConsecutiveLargeDevCount = 0U;
        s->LargeDevSign             = 0;
        s->CrystalLocked            = 0U;
        s->CrystalStableCount       = 0U;
        s->EffectiveActiveShiftK    = (uint8_t)effectiveIirShiftK;
    }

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

/*
 * Compact uint8_t variant writing per-microframe counts directly into
 * outPacketFramesU8[] in a single pass (HW ceiling 97 <= 255).
 * Supports 8, 16, 32, 64, or 128 packets (1..16 ms OUT URBs) with zero call overhead.
 */
NUDDC_FORCEINLINE uint32_t NuddcPacingFillUrbPacketsU8(
    NUDDC_PACING_STATE* s,
    uint32_t pacingMode,
    uint32_t numPackets,
    uint8_t* outPacketFramesU8)
{
    uint32_t i;
    uint32_t total = 0U;
    uint32_t maxF;

    if (s == NULL || outPacketFramesU8 == NULL || numPackets == 0U) {
        return 0U;
    }

    maxF = s->MaxFramesPerMicroframe;
    if (maxF > 255U) {
        maxF = 255U;
    }

    if (pacingMode == NUDDC_PACING_INFRA_BLK16 && numPackets == 128U) {
        uint64_t acc         = s->PhaseAcc32_32 + (s->Rate32_32 << 7);
        uint32_t totalTarget = (uint32_t)(acc >> 32);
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
            outPacketFramesU8[i] = (uint8_t)n;
            total += n;
        }
        return total;
    }

    if (pacingMode == NUDDC_PACING_SIMPLE_CHUNK) {
        uint64_t acc         = s->PhaseAcc32_32 + (s->Rate32_32 * (uint64_t)numPackets);
        uint32_t totalTarget = (uint32_t)(acc >> 32);
        uint32_t base;
        uint32_t rem;
        uint32_t extra;

        s->PhaseAcc32_32 = acc & 0xFFFFFFFFULL;

        base = totalTarget / numPackets;
        rem  = totalTarget % numPackets;

        if (base >= maxF) {
            base = maxF;
            rem  = 0U;
        }

        for (i = 0U; i < numPackets; ++i) {
            outPacketFramesU8[i] = (uint8_t)base;
        }

        extra = rem;
        for (i = numPackets; i > 0U && extra > 0U; --i) {
            uint32_t idx  = i - 1U;
            uint32_t room = maxF - (uint32_t)outPacketFramesU8[idx];
            uint32_t add  = (extra < room) ? extra : room;
            outPacketFramesU8[idx] = (uint8_t)((uint32_t)outPacketFramesU8[idx] + add);
            extra -= add;
        }

        total = (base * numPackets) + (rem - extra);
        return total;
    }

    /* Default: NUDDC_PACING_DELTA_SIGMA_1ST (register-hoisted single-pass loop) */
    {
        uint64_t acc  = s->PhaseAcc32_32;
        uint64_t rate = s->Rate32_32;

        for (i = 0U; i < numPackets; ++i) {
            uint32_t n;
            acc += rate;
            n    = (uint32_t)(acc >> 32);
            acc &= 0xFFFFFFFFULL;
            if (n > maxF) {
                n = maxF;
            }
            outPacketFramesU8[i] = (uint8_t)n;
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
