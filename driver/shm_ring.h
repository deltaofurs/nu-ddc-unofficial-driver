/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * shm_ring.h - NonPagedPoolNx shared memory ring allocation, UserMode mapping
 * in caller context, and crash-safe EvtFileCleanup unmapping.
 */
#pragma once

#include "driver.h"

_IRQL_requires_(PASSIVE_LEVEL)
VOID
NuddcShmOpenStreamInCallerContext(
    _In_ WDFDEVICE Device,
    _In_ WDFREQUEST Request
);

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcShmUpdateFormatMeta(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _In_ uint32_t SampleRateHz,
    _In_ uint32_t FormatTag,
    _In_ uint32_t AsioBufferFrames,
    _In_ uint32_t SilenceWord,
    _In_ uint32_t RingCapacityFrames
);

_IRQL_requires_(PASSIVE_LEVEL)
void
NuddcShmResetRingIndices(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);
