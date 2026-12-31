/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * precomp.h - Common WDK / KMDF 1.31 / USBDI kernel headers for nuddc_drv.sys
 * Target: Windows 10 2004-22H2 (NTDDI_WIN10_VB / Build 19045), KMDF 1.31, x64
 */
#pragma once

#ifndef POOL_NX_OPTIN
#define POOL_NX_OPTIN 1
#endif

/* Inline KeGetCurrentIrql() as direct mov rax, cr8 on x64 (zero HAL import call) */
#ifndef NT_INLINE_GET_CURRENT_IRQL
#define NT_INLINE_GET_CURRENT_IRQL 1
#endif

#pragma warning(push)
#pragma warning(disable: 4201) /* nameless struct/union in WDK headers */
#pragma warning(disable: 4214) /* bit field types other than int */
#include <ntifs.h>
#include <wdf.h>
#include <usb.h>
#include <usbdlib.h>
#include <usbbusif.h>
#include <wdfusb.h>
#include <ntintsafe.h>
#pragma warning(pop)

#include "../include/nuddc_abi.h"
#include "../include/nuddc_ks_bus.h"

/* Non-paged pure-GPR scalar memory helpers (defined in driver.c; 0 XMM, 0 rep, 0 CRT memset/memcpy) */
void
NuddcZeroMemScalar(
    _Out_writes_bytes_all_(Bytes) PVOID Dst,
    _In_ SIZE_T Bytes
);

void
NuddcCopyMemScalar(
    _Out_writes_bytes_all_(Bytes) PVOID Dst,
    _In_reads_bytes_(Bytes) const VOID* Src,
    _In_ SIZE_T Bytes
);

#include "uac2_desc_parse.h"
#pragma warning(push)
#pragma warning(disable: 28170) /* frozen pacing_core.h PAGE inline helpers */
#include "pacing_core.h"
#pragma warning(pop)

/* 4-byte pool tags (little-endian display in PoolMon / Driver Verifier) */
#define NUDDC_POOL_TAG_DESC  'DDUN'  /* USB config descriptor buffer */
#define NUDDC_POOL_TAG_DMA   'BDUN'  /* Isoch OUT & Feedback DMA buffers */
#define NUDDC_POOL_TAG_HOT   'HDUN'  /* Page-aligned 64B-isolated hot runtime block */

/* Security descriptor: SYSTEM Full, Admins Full, Authenticated Users R/W */
#define NUDDC_DEVICE_SDDL L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;AU)"
