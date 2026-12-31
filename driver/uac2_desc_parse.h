/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * uac2_desc_parse.h - Pure C UAC2 Configuration Descriptor parser.
 *
 * Compiles cleanly in both kernel mode (_KERNEL_MODE) and user-mode C/C++
 * unit tests. Validates bounds strictly on every descriptor to prevent
 * out-of-bounds reads on malformed descriptors.
 *
 * Verified against real WATERFALL NU-DDC (XMOS XU208, VID 20B1 / PID 3066)
 * 231-byte Configuration Descriptor:
 *   - AC IF=0, ClockSelector=40, ClockSource=41, FeatureUnit=10
 *   - AS OUT IF=1: Alt 0 (Zero-BW), Alt 1 (PCM32), Alt 2 (RAW_DATA DSD)
 *   - EP 0x01 OUT (776B, bInterval=1), EP 0x81 IN FB (4B, bInterval=4)
 *   - DFU IF=2 (detected & isolated; never touched by driver)
 */
#pragma once

#include "../include/nuddc_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Standard USB Descriptor types */
#define NUDDC_USB_DESC_CONFIGURATION    0x02U
#define NUDDC_USB_DESC_INTERFACE        0x04U
#define NUDDC_USB_DESC_ENDPOINT         0x05U
#define NUDDC_USB_DESC_DFU_FUNCTIONAL   0x21U
#define NUDDC_USB_DESC_CS_INTERFACE     0x24U
#define NUDDC_USB_DESC_CS_ENDPOINT      0x25U

/* USB Class / SubClass / Protocol */
#define NUDDC_USB_CLASS_AUDIO           0x01U
#define NUDDC_USB_SUBCLASS_AC           0x01U
#define NUDDC_USB_SUBCLASS_AS           0x02U
#define NUDDC_USB_PROTO_UAC2            0x20U

#define NUDDC_USB_CLASS_APP_SPEC        0xFEU
#define NUDDC_USB_SUBCLASS_DFU          0x01U

/* UAC2 AC CS_INTERFACE subtypes */
#define NUDDC_UAC2_AC_HEADER            0x01U
#define NUDDC_UAC2_AC_INPUT_TERMINAL    0x02U
#define NUDDC_UAC2_AC_OUTPUT_TERMINAL   0x03U
#define NUDDC_UAC2_AC_FEATURE_UNIT      0x06U
#define NUDDC_UAC2_AC_CLOCK_SOURCE      0x0AU
#define NUDDC_UAC2_AC_CLOCK_SELECTOR    0x0BU

/* UAC2 AS CS_INTERFACE / CS_ENDPOINT subtypes */
#define NUDDC_UAC2_AS_GENERAL           0x01U
#define NUDDC_UAC2_AS_FORMAT_TYPE       0x02U
#define NUDDC_UAC2_AS_EP_GENERAL        0x01U

/* UAC2 Format / Terminal constants */
#define NUDDC_UAC2_TERM_USB_STREAMING   0x0101U
#define NUDDC_UAC2_FORMAT_TYPE_I        0x01U
#define NUDDC_UAC2_FMT_BIT_PCM          0x00000001U
#define NUDDC_UAC2_FMT_BIT_RAW_DATA     0x80000000U

#define NUDDC_MAX_CLOCK_SELECTOR_PINS   4U

typedef enum _NUDDC_DESC_PARSE_STATUS {
    NUDDC_DESC_OK                  = 0,
    NUDDC_DESC_ERR_INVALID_PARAM   = 1,
    NUDDC_DESC_ERR_TRUNCATED       = 2,
    NUDDC_DESC_ERR_BAD_HEADER      = 3,
    NUDDC_DESC_ERR_MALFORMED_LEN   = 4,
    NUDDC_DESC_ERR_NO_AUDIO_CTRL   = 5,
    NUDDC_DESC_ERR_NO_PLAYBACK_ALT = 6
} NUDDC_DESC_PARSE_STATUS;

typedef struct _NUDDC_UAC2_DESC_INFO {
    /* Configuration header */
    uint8_t  ConfigValue;
    uint8_t  NumInterfaces;
    uint16_t TotalLength;

    /* AudioControl (IF 0) */
    uint8_t  HasAcInterface;
    uint8_t  AcInterfaceNumber;
    uint16_t BcdAdc;

    uint8_t  ClockSourceId;          /* Real HW: 41 (0x29) */
    uint8_t  ClockSourceAttr;        /* Real HW: 0x03 */
    uint8_t  ClockSourceControls;    /* Real HW: 0x07 */
    uint8_t  ClockSelectorId;        /* Real HW: 40 (0x28) */
    uint8_t  ClockSelectorNumPins;   /* Real HW: 1 */
    uint8_t  ClockSelectorControls;  /* Real HW: 0x03 */
    uint8_t  ClockSelectorPins[NUDDC_MAX_CLOCK_SELECTOR_PINS]; /* Real HW: [41] */

    uint8_t  InputTerminalId;        /* Real HW: 2 (USB_STREAMING) */
    uint8_t  InputTerminalClockId;   /* Real HW: 40 */
    uint8_t  InputTerminalChannels;  /* Real HW: 2 */
    uint8_t  FeatureUnitId;          /* Real HW: 10 (0x0A) */
    uint8_t  FeatureUnitSourceId;    /* Real HW: 2 */
    uint8_t  FeatureUnitChannels;    /* Real HW: 2 (Master + L + R => 3 controls) */
    uint8_t  OutputTerminalId;       /* Real HW: 20 (0x14) */
    uint8_t  OutputTerminalSourceId; /* Real HW: 10 */
    uint32_t FeatureUnitControls[3]; /* [0]=Master, [1]=Ch1(L), [2]=Ch2(R) */

    /* AudioStreaming OUT (IF 1) */
    uint8_t       HasAsZeroBwAlt0;
    uint8_t       AsOutInterfaceNumber; /* Real HW: 1 */
    uint16_t      Reserved0;
    uint32_t      AltCapCount;          /* Real HW: 2 */
    NUDDC_ALT_CAP AltCaps[NUDDC_MAX_ALT_CAPS];
    int32_t       PcmAltIndex;          /* Index into AltCaps (-1 if none) */
    int32_t       DsdRawAltIndex;       /* Index into AltCaps (-1 if none) */

    /* DFU (IF 2) - detected solely to confirm non-interference */
    uint8_t  HasDfuInterface;
    uint8_t  DfuInterfaceNumber;     /* Real HW: 2 */
    uint16_t DfuDetachTimeoutMs;     /* Real HW: 250 */
    uint16_t DfuTransferSize;        /* Real HW: 64 */
    uint16_t DfuBcdVersion;          /* Real HW: 0x0110 */
} NUDDC_UAC2_DESC_INFO;

#ifdef _KERNEL_MODE
#pragma code_seg(push, "PAGE")
#define NUDDC_DESC_PAGED_CODE() PAGED_CODE()
#else
#define NUDDC_DESC_PAGED_CODE() ((void)0)
#endif

static __inline uint16_t NuddcReadLe16(const uint8_t* p)
{
    NUDDC_DESC_PAGED_CODE();
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static __inline uint32_t NuddcReadLe32(const uint8_t* p)
{
    NUDDC_DESC_PAGED_CODE();
    return ((uint32_t)p[0])
         | (((uint32_t)p[1]) << 8)
         | (((uint32_t)p[2]) << 16)
         | (((uint32_t)p[3]) << 24);
}

static __inline void NuddcDescZeroMem(void* dst, uint32_t bytes)
{
    NUDDC_DESC_PAGED_CODE();
#ifdef _KERNEL_MODE
    if (bytes >= 64U) {
        NuddcZeroMemScalar(dst, (SIZE_T)bytes);
        return;
    }
    RtlZeroMemory(dst, bytes);
#else
    volatile uint8_t* b = (volatile uint8_t*)dst;
    uint32_t i;
    for (i = 0U; i < bytes; ++i) {
        b[i] = 0U;
    }
#endif
}

static __inline void NuddcCommitPendingAlt(
    NUDDC_UAC2_DESC_INFO* info,
    int* pHasPending,
    const NUDDC_ALT_CAP* pending,
    uint8_t pendingTerminalLink,
    uint8_t pendingChannels)
{
    NUDDC_DESC_PAGED_CODE();
    if (*pHasPending == 0) {
        return;
    }
    *pHasPending = 0;

    /* Must be an AudioStreaming OUT playback alt with an Isoch OUT data EP */
    if (pending->OutEpAddress == 0U || (pending->OutEpAddress & 0x80U) != 0U) {
        return;
    }
    if (pending->FormatTag == NUDDC_FMT_NONE || pendingChannels != NUDDC_CHANNELS) {
        return;
    }
    if (info->InputTerminalId != 0U && pendingTerminalLink != 0U &&
        pendingTerminalLink != info->InputTerminalId) {
        return;
    }

    if (info->AltCapCount < NUDDC_MAX_ALT_CAPS) {
        uint32_t idx = info->AltCapCount;
        info->AltCaps[idx] = *pending;
        info->AltCapCount++;
        info->AsOutInterfaceNumber = pending->InterfaceNumber;

        if (pending->FormatTag == NUDDC_FMT_PCM_S32LE &&
            pending->SubslotSize == 4U &&
            pending->BitResolution == 32U &&
            info->PcmAltIndex < 0) {
            info->PcmAltIndex = (int32_t)idx;
        } else if (pending->FormatTag == NUDDC_FMT_DSD_U32_BE &&
                   pending->SubslotSize == 4U &&
                   pending->BitResolution == 32U &&
                   info->DsdRawAltIndex < 0) {
            info->DsdRawAltIndex = (int32_t)idx;
        }
    }
}

/*
 * Parse a complete USB Configuration Descriptor byte buffer (Config Index 0).
 * Safe against truncated or malformed input.
 */
static __inline NUDDC_DESC_PARSE_STATUS NuddcParseUac2ConfigDescriptor(
    const uint8_t* descBuf,
    uint32_t descLen,
    NUDDC_UAC2_DESC_INFO* outInfo)
{
    uint16_t totalLen;
    uint32_t offset;
    uint8_t  curIfNum    = 0xFFU;
    uint8_t  curAlt      = 0U;
    uint8_t  curClass    = 0U;
    uint8_t  curSubClass = 0U;
    uint8_t  curProto    = 0U;

    int           hasPendingAlt = 0;
    NUDDC_ALT_CAP pendingAlt;
    uint8_t       pendingTermLink = 0U;
    uint8_t       pendingChannels = 0U;
    uint8_t       lastEpAddr      = 0U;

    NUDDC_DESC_PAGED_CODE();

    if (descBuf == NULL || outInfo == NULL) {
        return NUDDC_DESC_ERR_INVALID_PARAM;
    }

    NuddcDescZeroMem(outInfo, (uint32_t)sizeof(NUDDC_UAC2_DESC_INFO));
    outInfo->PcmAltIndex    = -1;
    outInfo->DsdRawAltIndex = -1;
    outInfo->DfuInterfaceNumber = 0xFFU;

    if (descLen < 9U) {
        return NUDDC_DESC_ERR_TRUNCATED;
    }

    /* Validate Configuration Descriptor header */
    if (descBuf[0] < 9U || descBuf[1] != NUDDC_USB_DESC_CONFIGURATION) {
        return NUDDC_DESC_ERR_BAD_HEADER;
    }

    totalLen = NuddcReadLe16(descBuf + 2);
    if (totalLen < descBuf[0]) {
        return NUDDC_DESC_ERR_MALFORMED_LEN;
    }
    if ((uint32_t)totalLen > descLen) {
        return NUDDC_DESC_ERR_TRUNCATED;
    }

    outInfo->TotalLength   = totalLen;
    outInfo->NumInterfaces = descBuf[4];
    outInfo->ConfigValue   = descBuf[5];

    NuddcDescZeroMem(&pendingAlt, (uint32_t)sizeof(pendingAlt));

    offset = descBuf[0];
    while (offset < (uint32_t)totalLen) {
        const uint8_t* d = descBuf + offset;
        uint8_t len;
        uint8_t type;

        if (offset + 2U > (uint32_t)totalLen) {
            return NUDDC_DESC_ERR_TRUNCATED;
        }

        len  = d[0];
        type = d[1];
        if (len < 2U) {
            return NUDDC_DESC_ERR_MALFORMED_LEN;
        }
        if (offset + (uint32_t)len > (uint32_t)totalLen) {
            return NUDDC_DESC_ERR_TRUNCATED;
        }

        if (type == NUDDC_USB_DESC_INTERFACE) {
            if (len < 9U) {
                return NUDDC_DESC_ERR_MALFORMED_LEN;
            }

            /* Finalize previous AS Alt if one was in progress */
            NuddcCommitPendingAlt(
                outInfo, &hasPendingAlt, &pendingAlt, pendingTermLink, pendingChannels);

            curIfNum    = d[2];
            curAlt      = d[3];
            curClass    = d[5];
            curSubClass = d[6];
            curProto    = d[7];
            lastEpAddr  = 0U;

            if (curClass == NUDDC_USB_CLASS_AUDIO &&
                curSubClass == NUDDC_USB_SUBCLASS_AC &&
                curProto == NUDDC_USB_PROTO_UAC2) {
                if (outInfo->HasAcInterface == 0U) {
                    outInfo->HasAcInterface    = 1U;
                    outInfo->AcInterfaceNumber = curIfNum;
                }
            } else if (curClass == NUDDC_USB_CLASS_AUDIO &&
                       curSubClass == NUDDC_USB_SUBCLASS_AS &&
                       curProto == NUDDC_USB_PROTO_UAC2) {
                if (curAlt == 0U && d[4] == 0U) {
                    outInfo->HasAsZeroBwAlt0 = 1U;
                } else if (curAlt > 0U) {
                    NuddcDescZeroMem(&pendingAlt, (uint32_t)sizeof(pendingAlt));
                    pendingAlt.InterfaceNumber = curIfNum;
                    pendingAlt.AltSetting      = curAlt;
                    pendingTermLink = 0U;
                    pendingChannels = 0U;
                    hasPendingAlt   = 1;
                }
            } else if (curClass == NUDDC_USB_CLASS_APP_SPEC &&
                       curSubClass == NUDDC_USB_SUBCLASS_DFU) {
                outInfo->HasDfuInterface    = 1U;
                outInfo->DfuInterfaceNumber = curIfNum;
            }
        } else if (type == NUDDC_USB_DESC_CS_INTERFACE) {
            if (len < 3U) {
                return NUDDC_DESC_ERR_MALFORMED_LEN;
            }
            if (curClass == NUDDC_USB_CLASS_AUDIO &&
                curSubClass == NUDDC_USB_SUBCLASS_AC &&
                curProto == NUDDC_USB_PROTO_UAC2) {
                uint8_t subtype = d[2];
                switch (subtype) {
                case NUDDC_UAC2_AC_HEADER:
                    if (len >= 9U) {
                        outInfo->BcdAdc = NuddcReadLe16(d + 3);
                    }
                    break;
                case NUDDC_UAC2_AC_CLOCK_SOURCE:
                    if (len >= 8U && outInfo->ClockSourceId == 0U) {
                        outInfo->ClockSourceId       = d[3];
                        outInfo->ClockSourceAttr     = d[4];
                        outInfo->ClockSourceControls = d[5];
                    }
                    break;
                case NUDDC_UAC2_AC_CLOCK_SELECTOR:
                    if (len >= 7U) {
                        uint8_t nrPins = d[4];
                        if ((uint32_t)len >= (7U + (uint32_t)nrPins) && outInfo->ClockSelectorId == 0U) {
                            uint8_t pIdx;
                            outInfo->ClockSelectorId       = d[3];
                            outInfo->ClockSelectorNumPins  = nrPins;
                            outInfo->ClockSelectorControls = d[5U + nrPins];
                            for (pIdx = 0U; pIdx < nrPins && pIdx < NUDDC_MAX_CLOCK_SELECTOR_PINS; ++pIdx) {
                                outInfo->ClockSelectorPins[pIdx] = d[5U + pIdx];
                            }
                        }
                    }
                    break;
                case NUDDC_UAC2_AC_INPUT_TERMINAL:
                    if (len >= 17U) {
                        uint16_t termType = NuddcReadLe16(d + 4);
                        if (termType == NUDDC_UAC2_TERM_USB_STREAMING &&
                            outInfo->InputTerminalId == 0U) {
                            outInfo->InputTerminalId       = d[3];
                            outInfo->InputTerminalClockId  = d[7];
                            outInfo->InputTerminalChannels = d[8];
                        }
                    }
                    break;
                case NUDDC_UAC2_AC_FEATURE_UNIT:
                    if (len >= 10U && ((len - 6U) % 4U) == 0U) {
                        uint8_t fuId    = d[3];
                        uint8_t srcId   = d[4];
                        uint8_t numCtrl = (uint8_t)((len - 6U) / 4U);
                        if (outInfo->FeatureUnitId == 0U ||
                            (outInfo->InputTerminalId != 0U && srcId == outInfo->InputTerminalId)) {
                            uint8_t ch;
                            outInfo->FeatureUnitId       = fuId;
                            outInfo->FeatureUnitSourceId = srcId;
                            outInfo->FeatureUnitChannels =
                                (uint8_t)((numCtrl > 0U) ? (numCtrl - 1U) : 0U);
                            for (ch = 0U; ch < numCtrl && ch < 3U; ++ch) {
                                outInfo->FeatureUnitControls[ch] = NuddcReadLe32(d + 5U + ((uint32_t)ch * 4U));
                            }
                        }
                    }
                    break;
                case NUDDC_UAC2_AC_OUTPUT_TERMINAL:
                    if (len >= 12U && outInfo->OutputTerminalId == 0U) {
                        outInfo->OutputTerminalId       = d[3];
                        outInfo->OutputTerminalSourceId = d[7];
                    }
                    break;
                default:
                    break;
                }
            } else if (hasPendingAlt != 0 &&
                       curClass == NUDDC_USB_CLASS_AUDIO &&
                       curSubClass == NUDDC_USB_SUBCLASS_AS &&
                       curProto == NUDDC_USB_PROTO_UAC2) {
                uint8_t subtype = d[2];
                if (subtype == NUDDC_UAC2_AS_GENERAL && len >= 16U) {
                    uint8_t  fmtType = d[5];
                    uint32_t bmFmts  = NuddcReadLe32(d + 6);
                    pendingTermLink  = d[3];
                    pendingChannels  = d[10];
                    if (fmtType == NUDDC_UAC2_FORMAT_TYPE_I) {
                        if ((bmFmts & NUDDC_UAC2_FMT_BIT_PCM) != 0U) {
                            pendingAlt.FormatTag = (uint8_t)NUDDC_FMT_PCM_S32LE;
                        } else if ((bmFmts & NUDDC_UAC2_FMT_BIT_RAW_DATA) != 0U) {
                            pendingAlt.FormatTag = (uint8_t)NUDDC_FMT_DSD_U32_BE;
                        }
                    }
                } else if (subtype == NUDDC_UAC2_AS_FORMAT_TYPE && len >= 6U) {
                    if (d[3] == NUDDC_UAC2_FORMAT_TYPE_I) {
                        pendingAlt.SubslotSize   = d[4];
                        pendingAlt.BitResolution = d[5];
                    }
                }
            }
        } else if (type == NUDDC_USB_DESC_ENDPOINT && hasPendingAlt != 0) {
            if (len < 7U) {
                return NUDDC_DESC_ERR_MALFORMED_LEN;
            }
            {
                uint8_t  epAddr   = d[2];
                uint8_t  bmAttr   = d[3];
                uint16_t rawMax   = NuddcReadLe16(d + 4);
                uint16_t pktBytes = (uint16_t)(rawMax & 0x07FFU);
                uint16_t mult     = (uint16_t)(((rawMax >> 11) & 0x03U) + 1U);
                uint16_t maxPkt   = (uint16_t)(pktBytes * mult);
                uint8_t  interval = d[6];
                uint8_t  xferType = (uint8_t)(bmAttr & 0x03U);
                uint8_t  usage    = (uint8_t)((bmAttr >> 4) & 0x03U);

                lastEpAddr = epAddr;

                if (xferType == 0x01U) { /* Isochronous */
                    if ((epAddr & 0x80U) == 0U && usage == 0x00U) {
                        /* Isoch OUT Data Endpoint */
                        pendingAlt.OutEpAddress     = epAddr;
                        pendingAlt.OutMaxPacketSize = maxPkt;
                        pendingAlt.OutEpInterval    = interval;
                    } else if ((epAddr & 0x80U) != 0U && usage == 0x01U) {
                        /* Isoch IN Explicit Feedback Endpoint */
                        pendingAlt.FbEpAddress     = epAddr;
                        pendingAlt.FbMaxPacketSize = maxPkt;
                        pendingAlt.FbEpInterval    = interval;
                    }
                }
            }
        } else if (type == NUDDC_USB_DESC_CS_ENDPOINT && hasPendingAlt != 0) {
            if (len >= 8U && d[2] == NUDDC_UAC2_AS_EP_GENERAL &&
                lastEpAddr == pendingAlt.OutEpAddress && lastEpAddr != 0U) {
                pendingAlt.LockDelayUnits = d[5];
                pendingAlt.LockDelayValue = NuddcReadLe16(d + 6);
            }
        } else if (type == NUDDC_USB_DESC_DFU_FUNCTIONAL &&
                   curClass == NUDDC_USB_CLASS_APP_SPEC &&
                   curSubClass == NUDDC_USB_SUBCLASS_DFU) {
            if (len >= 9U) {
                outInfo->DfuDetachTimeoutMs = NuddcReadLe16(d + 3);
                outInfo->DfuTransferSize    = NuddcReadLe16(d + 5);
                outInfo->DfuBcdVersion      = NuddcReadLe16(d + 7);
            }
        }

        offset += (uint32_t)len;
    }

    /* Finalize trailing AS Alt if active */
    NuddcCommitPendingAlt(
        outInfo, &hasPendingAlt, &pendingAlt, pendingTermLink, pendingChannels);

    if (outInfo->HasAcInterface == 0U) {
        return NUDDC_DESC_ERR_NO_AUDIO_CTRL;
    }
    if (outInfo->PcmAltIndex < 0) {
        return NUDDC_DESC_ERR_NO_PLAYBACK_ALT;
    }

    return NUDDC_DESC_OK;
}

#ifdef _KERNEL_MODE
#pragma code_seg(pop)
#endif

#ifdef __cplusplus
}
#endif
