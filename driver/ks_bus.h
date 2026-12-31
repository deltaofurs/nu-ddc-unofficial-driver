/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * ks_bus.h - Parent KMDF static child PDO enumeration (EnableWasapiChild) and
 * direct kernel-mode bus interface (GUID_NUDDC_KS_BUS_INTERFACE) for nuddc_ks.sys.
 */
#pragma once

#include "driver.h"

/*
 * Read EnableWasapiChild (REG_DWORD, default 0) from the device hardware key.
 * When non-zero, enumerate static child PDO NUDDC_ENUM\VID_20B1&PID_3066&KS
 * and expose GUID_NUDDC_KS_BUS_INTERFACE.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcKsBusInitInDeviceAdd(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);

/* Zero-array scalar 8-slot PKEVENT pack (eliminates /GS stack buffer in DPC & SignalAll) */
C_ASSERT(NUDDC_KS_MAX_NOTIFY_EVENTS == 8);
typedef struct _NUDDC_WAVERT_EVENT_PACK {
    PKEVENT E0;
    PKEVENT E1;
    PKEVENT E2;
    PKEVENT E3;
    PKEVENT E4;
    PKEVENT E5;
    PKEVENT E6;
    PKEVENT E7;
    uint32_t Count;
} NUDDC_WAVERT_EVENT_PACK;
C_ASSERT(FIELD_OFFSET(NUDDC_WAVERT_EVENT_PACK, E7) == (7U * sizeof(PKEVENT)));

_IRQL_requires_(DISPATCH_LEVEL)
void
NuddcCaptureWaveRtEventsLocked(
    _In_    PNUDDC_KS_STATE Ks,
    _Inout_ NUDDC_WAVERT_EVENT_PACK* Pack
);

_IRQL_requires_max_(DISPATCH_LEVEL)
void
NuddcSignalWaveRtEventPack(
    _In_ const NUDDC_WAVERT_EVENT_PACK* Pack
);

/*
 * Signal all registered WaveRT notification events safely outside Engine.SpinLock
 * (used on SurpriseRemoval / StopAndDrain error wakeups).
 */
_IRQL_requires_max_(DISPATCH_LEVEL)
__declspec(noinline) void
NuddcKsSignalAllNotifyEvents(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);

/*
 * Helper to refresh WASAPI feature flags inside NUDDC_CAPS_OUT.
 */
static __inline void
NuddcKsRefreshCapsFeatureFlags(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx,
    _Inout_ NUDDC_CAPS_OUT* Caps
)
{
    Caps->FeaturesFlags &= ~(NUDDC_FEAT_WASAPI_CHILD_ENABLED | NUDDC_FEAT_WASAPI_KS_CONNECTED);
    if (DevCtx->Ks.WasapiChildEnabled) {
        Caps->FeaturesFlags |= NUDDC_FEAT_WASAPI_CHILD_ENABLED;
    }
    if (ReadAcquire(&DevCtx->Ks.KsChildConnected) != 0) {
        Caps->FeaturesFlags |= NUDDC_FEAT_WASAPI_KS_CONNECTED;
    }
}
