/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * stream_engine.h - Pre-allocated Isoch OUT (EP 0x01) + Feedback IN (EP 0x81)
 * URB streaming engine, live tuning, and lock-free shared ring consumer.
 */
#pragma once

#include "driver.h"

/* Caller MUST hold DevCtx->ControlLock and ensure 0 active URBs */
_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamFreePools(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);

/* Caller MUST hold DevCtx->ControlLock */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcStreamStart(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);

/* Caller MUST hold DevCtx->ControlLock */
_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamStopAndDrain(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN ReturnToAlt0,
    _In_ BOOLEAN MarkErrorState,
    _In_ BOOLEAN GracefulPostroll,
    _In_ BOOLEAN KeepPoolsForReuse
);

/* S3/D3 power-suspend drain (Caller MUST hold DevCtx->ControlLock) */
_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamSuspendAndDrain(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN ReturnToAlt0
);

/* WDFFILEOBJECT lifetime-bound telemetry lease (auto-released in EvtFileCleanup) */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcStreamSetTelemetryLease(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDFFILEOBJECT FileObject,
    _In_ BOOLEAN Enable
);

/* Mark FileObject cleaned up & release TelemetryLease under SpinLock (caller holds ControlLock) */
_IRQL_requires_max_(DISPATCH_LEVEL)
void
NuddcStreamCleanupFileLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ WDFFILEOBJECT FileObject
);

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamLoadPersistedTuning(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcStreamApplyLiveTuning(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ const NUDDC_TUNING_PARAMS* Requested,
    _Out_ NUDDC_TUNING_PARAMS* EffectiveOut
);

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamGetStats(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN ResetInterval,
    _Out_ NUDDC_STATS_OUT* OutStats
);

/* Additive PAGE-only live ASIO SHM / CPU / buffer observability (IOCTL 0x808) */
_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamGetAsioInfo(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _Out_ NUDDC_ASIO_INFO_OUT* OutInfo
);

/* Re-apply idle tuning clamp at PASSIVE_LEVEL (zero PAGE calls under SpinLock) */
_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcStreamReclampIdleTuning(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN PublishToAsioShm
);

/* Zero-padded 28B CAS-checked metadata sub-struct (enables 1-call equality check in .text) */
typedef struct _NUDDC_LIVE_TUNING_CAS_META {
    uint32_t RateHz;
    uint32_t KsBufferFrames;
    uint32_t KsNotificationCount;
    LONG     StreamState;
    uint16_t RequestedPrerollMs;
    uint8_t  IsWasapiWithBuf;
    uint8_t  KsPacketMode;
    uint8_t  KsFrameStrideBytes;
    uint8_t  PoolAllocated;
    uint8_t  PoolMaxUrbMs;
    uint8_t  PoolOutSlots;
    uint8_t  PoolMaxFbUrbMs;
    uint8_t  ReservedPad[3];
} NUDDC_LIVE_TUNING_CAS_META;
C_ASSERT(sizeof(NUDDC_LIVE_TUNING_CAS_META) == 28);

/* Shared SpinLock snapshot of live tuning + WaveRT geometry (used by stream_engine, ks_bus, ioctl) */
typedef struct _NUDDC_LIVE_TUNING_SNAPSHOT {
    NUDDC_TUNING_PARAMS        ActiveTuning;
    NUDDC_LIVE_TUNING_CAS_META Cas;
    uint32_t                   AsioShmRateHz;
    uint8_t                    ChainedMdlFallbackLatched;
} NUDDC_LIVE_TUNING_SNAPSHOT;

/* Shared non-paged SpinLock snapshot/commit helpers (eliminates per-TU duplicates from .text) */
void
NuddcRefreshEngineDerivedFlagsLocked(
    _Inout_ PNUDDC_STREAM_ENGINE Eng
);

_IRQL_requires_max_(DISPATCH_LEVEL)
void
NuddcStreamLiveTuningSnapshotLocked(
    _In_  PNUDDC_DEVICE_CONTEXT DevCtx,
    _Out_ NUDDC_LIVE_TUNING_SNAPSHOT* Snap
);

_IRQL_requires_max_(DISPATCH_LEVEL)
BOOLEAN
NuddcStreamCommitFormatLocked(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ BOOLEAN IsAsio,
    _In_ uint32_t ExpectedTuningGen,
    _In_ uint32_t SampleRateHz,
    _In_ int8_t RateSlot,
    _In_ uint32_t FormatTag,
    _In_ uint32_t BufferFrames,
    _In_ uint32_t SilenceWord,
    _In_ const NUDDC_ALT_CAP* AltCap,
    _In_ const NUDDC_TUNING_PARAMS* ClampedTuning,
    _In_ uint16_t NewRequestedPrerollMs,
    _In_ uint32_t RingCap
);

/* Single-instance PAGE wrappers avoiding multi-TU static-inline duplication */
_IRQL_requires_(PASSIVE_LEVEL)
uint32_t
NuddcKernelSampleRateToBit(
    _In_ uint32_t RateHz
);

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcKernelTuningInitDefaults(
    _Out_ NUDDC_TUNING_PARAMS* Out,
    _In_ uint32_t SampleRateHz
);

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcKernelTuningApplyClamp(
    _Inout_ NUDDC_TUNING_PARAMS* Params,
    _In_ uint32_t SampleRateHz
);

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcKernelTuningApplyClampForWasapi(
    _Inout_ NUDDC_TUNING_PARAMS* Params,
    _In_ uint32_t SampleRateHz,
    _In_ uint32_t WaveRtBufferFrames,
    _In_ uint32_t NotificationCount,
    _In_ uint32_t IsPacketMode
);

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcKernelTuningApplyZeroCopyStrideClamp(
    _Inout_ NUDDC_TUNING_PARAMS* Params,
    _In_ uint8_t FrameStrideBytes
);

_IRQL_requires_(PASSIVE_LEVEL)
uint32_t
NuddcKernelResolveWasapiEffPacketMode(
    _In_ uint32_t SampleRateHz,
    _In_ uint32_t BufferFrames,
    _In_ uint32_t NotificationCount,
    _In_ uint32_t IsPacketMode
);

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcKernelClampTuningForSession(
    _Inout_ NUDDC_TUNING_PARAMS* Params,
    _In_    uint32_t RateHz,
    _In_    BOOLEAN IsWasapi,
    _In_    uint32_t KsBufferFrames,
    _In_    uint32_t KsNotificationCount,
    _In_    uint8_t KsPacketMode,
    _In_    uint8_t KsFrameStrideBytes
);
