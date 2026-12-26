/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * uac2_desc.h - Kernel wrapper for retrieving and parsing the USB Config Descriptor.
 */
#pragma once

#include "driver.h"

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS
NuddcDescFetchAndParse(
    _In_ PNUDDC_DEVICE_CONTEXT DevCtx
);
