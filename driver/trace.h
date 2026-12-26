/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * trace.h - Minimal diagnostic logging for nuddc_drv.sys.
 *
 * Completely zero-cost in Release (!DBG) builds; never invoked in the
 * steady-state DISPATCH_LEVEL audio hot path.
 */
#pragma once

#ifdef DBG
#define NUDDC_LOG_ERR(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVAUDIO_ID, DPFLTR_ERROR_LEVEL, "[nuddc][ERR] " fmt "\n", __VA_ARGS__)
#define NUDDC_LOG_WARN(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVAUDIO_ID, DPFLTR_WARNING_LEVEL, "[nuddc][WRN] " fmt "\n", __VA_ARGS__)
#define NUDDC_LOG_INFO(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVAUDIO_ID, DPFLTR_INFO_LEVEL, "[nuddc][INF] " fmt "\n", __VA_ARGS__)
#else
#define NUDDC_LOG_ERR(fmt, ...)  ((void)0)
#define NUDDC_LOG_WARN(fmt, ...) ((void)0)
#define NUDDC_LOG_INFO(fmt, ...) ((void)0)
#endif
