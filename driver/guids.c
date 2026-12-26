/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * guids.c - Dedicated GUID instantiation translation unit for nuddc_drv.sys.
 *
 * Includes <initguid.h> BEFORE WDK USB headers and shared NU-DDC headers so
 * official WDK GUIDs (GUID_USB_CAPABILITY_CHAINED_MDLS, USB_BUS_INTERFACE_USBDI_GUID)
 * and NU-DDC interface GUIDs (GUID_DEVINTERFACE_NUDDC, GUID_NUDDC_KS_BUS_INTERFACE)
 * are instantiated directly from canonical headers with zero hand-typed copies.
 */
#pragma warning(push)
#pragma warning(disable: 4201) /* nameless struct/union in WDK headers */
#pragma warning(disable: 4214) /* bit field types other than int */
#include <initguid.h>
#include <ntifs.h>
#include <usb.h>
#include <usbdlib.h>
#include <usbbusif.h>
#pragma warning(pop)

#include "../include/nuddc_abi.h"
#include "../include/nuddc_ks_bus.h"

/* Custom device setup class GUID matching inf/nuddc_asio_only.inf & inf/nuddc_hybrid.inf */
DEFINE_GUID(GUID_DEVCLASS_NUDDC,
    0x6e3d7a41, 0x9b12, 0x4f8c, 0xa3, 0x10, 0x20, 0xb1, 0x30, 0x66, 0x00, 0x10);
