/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * test_uac2_desc.cpp - Regression test directly exercising driver/uac2_desc_parse.h
 * against the verbatim 231-byte raw Configuration Descriptor captured from the real
 * WATERFALL NU-DDC (XMOS XU208, VID 20B1 / PID 3066, docs/device_profile.md Sec 5.3),
 * plus exhaustive malformed / truncated descriptor fuzzing.
 */

#include "uac2_desc_parse.h"
#include "test_framework.h"

#include <cstdint>
#include <cstring>
#include <vector>

namespace {

/* Verbatim 231-byte Config Descriptor from docs/device_profile.md Section 5.3 */
constexpr uint8_t kRealNuDdcConfigDesc[] = {
    /* 0000 */ 0x09, 0x02, 0xE7, 0x00, 0x03, 0x01, 0x00, 0x80, 0xFA, 0x08, 0x0B, 0x00, 0x02, 0x01, 0x00, 0x20,
    /* 0010 */ 0x00, 0x09, 0x04, 0x00, 0x00, 0x00, 0x01, 0x01, 0x20, 0x03, 0x09, 0x24, 0x01, 0x00, 0x02, 0x08,
    /* 0020 */ 0x48, 0x00, 0x00, 0x08, 0x24, 0x0A, 0x29, 0x03, 0x07, 0x00, 0x09, 0x08, 0x24, 0x0B, 0x28, 0x01,
    /* 0030 */ 0x29, 0x03, 0x08, 0x11, 0x24, 0x02, 0x02, 0x01, 0x01, 0x00, 0x28, 0x02, 0x00, 0x00, 0x00, 0x00,
    /* 0040 */ 0x0B, 0x00, 0x00, 0x06, 0x12, 0x24, 0x06, 0x0A, 0x02, 0x0F, 0x00, 0x00, 0x00, 0x0F, 0x00, 0x00,
    /* 0050 */ 0x00, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x24, 0x03, 0x14, 0x01, 0x03, 0x00, 0x0A, 0x28, 0x00,
    /* 0060 */ 0x00, 0x00, 0x09, 0x04, 0x01, 0x00, 0x00, 0x01, 0x02, 0x20, 0x04, 0x09, 0x04, 0x01, 0x01, 0x02,
    /* 0070 */ 0x01, 0x02, 0x20, 0x04, 0x10, 0x24, 0x01, 0x02, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00,
    /* 0080 */ 0x00, 0x00, 0x00, 0x0B, 0x06, 0x24, 0x02, 0x01, 0x04, 0x20, 0x07, 0x05, 0x01, 0x05, 0x08, 0x03,
    /* 0090 */ 0x01, 0x08, 0x25, 0x01, 0x00, 0x00, 0x02, 0x08, 0x00, 0x07, 0x05, 0x81, 0x11, 0x04, 0x00, 0x04,
    /* 00A0 */ 0x09, 0x04, 0x01, 0x02, 0x02, 0x01, 0x02, 0x20, 0x04, 0x10, 0x24, 0x01, 0x02, 0x00, 0x01, 0x00,
    /* 00B0 */ 0x00, 0x00, 0x80, 0x02, 0x00, 0x00, 0x00, 0x00, 0x0B, 0x06, 0x24, 0x02, 0x01, 0x04, 0x20, 0x07,
    /* 00C0 */ 0x05, 0x01, 0x05, 0x08, 0x03, 0x01, 0x08, 0x25, 0x01, 0x00, 0x00, 0x02, 0x08, 0x00, 0x07, 0x05,
    /* 00D0 */ 0x81, 0x11, 0x04, 0x00, 0x04, 0x09, 0x04, 0x02, 0x00, 0x00, 0xFE, 0x01, 0x01, 0x0A, 0x09, 0x21,
    /* 00E0 */ 0x07, 0xFA, 0x00, 0x40, 0x00, 0x10, 0x01
};

static_assert(sizeof(kRealNuDdcConfigDesc) == 231, "Real NU-DDC Config Descriptor must be 231 bytes");

}  // namespace

NUDDC_TEST(ParseReal231ByteNuDdcDescriptorExact) {
    NUDDC_UAC2_DESC_INFO info{};
    const NUDDC_DESC_PARSE_STATUS st = NuddcParseUac2ConfigDescriptor(
        kRealNuDdcConfigDesc,
        static_cast<uint32_t>(sizeof(kRealNuDdcConfigDesc)),
        &info);
    NUDDC_ASSERT_TRUE(st == NUDDC_DESC_OK);

    /* Configuration Header */
    NUDDC_EXPECT_EQ(info.ConfigValue, static_cast<uint8_t>(1));
    NUDDC_EXPECT_EQ(info.NumInterfaces, static_cast<uint8_t>(3));
    NUDDC_EXPECT_EQ(info.TotalLength, static_cast<uint16_t>(231));

    /* AudioControl Interface 0 & Clock Topology */
    NUDDC_EXPECT_EQ(info.HasAcInterface, static_cast<uint8_t>(1));
    NUDDC_EXPECT_EQ(info.AcInterfaceNumber, static_cast<uint8_t>(0));
    NUDDC_EXPECT_EQ(info.BcdAdc, static_cast<uint16_t>(0x0200));

    NUDDC_EXPECT_EQ(info.ClockSelectorId, static_cast<uint8_t>(40));   /* 0x28 */
    NUDDC_EXPECT_EQ(info.ClockSelectorNumPins, static_cast<uint8_t>(1));
    NUDDC_EXPECT_EQ(info.ClockSelectorPins[0], static_cast<uint8_t>(41));
    NUDDC_EXPECT_EQ(info.ClockSelectorControls, static_cast<uint8_t>(0x03));

    NUDDC_EXPECT_EQ(info.ClockSourceId, static_cast<uint8_t>(41));     /* 0x29 */
    NUDDC_EXPECT_EQ(info.ClockSourceAttr, static_cast<uint8_t>(0x03));
    NUDDC_EXPECT_EQ(info.ClockSourceControls, static_cast<uint8_t>(0x07));

    /* Terminals & Feature Unit 10 (0x0A) */
    NUDDC_EXPECT_EQ(info.InputTerminalId, static_cast<uint8_t>(2));
    NUDDC_EXPECT_EQ(info.InputTerminalClockId, static_cast<uint8_t>(40));
    NUDDC_EXPECT_EQ(info.InputTerminalChannels, static_cast<uint8_t>(2));

    NUDDC_EXPECT_EQ(info.FeatureUnitId, static_cast<uint8_t>(10));     /* 0x0A */
    NUDDC_EXPECT_EQ(info.FeatureUnitSourceId, static_cast<uint8_t>(2));
    NUDDC_EXPECT_EQ(info.FeatureUnitChannels, static_cast<uint8_t>(2));
    NUDDC_EXPECT_EQ(info.FeatureUnitControls[0], 0x0000000FU);
    NUDDC_EXPECT_EQ(info.FeatureUnitControls[1], 0x0000000FU);
    NUDDC_EXPECT_EQ(info.FeatureUnitControls[2], 0x0000000FU);

    NUDDC_EXPECT_EQ(info.OutputTerminalId, static_cast<uint8_t>(20));  /* 0x14 */
    NUDDC_EXPECT_EQ(info.OutputTerminalSourceId, static_cast<uint8_t>(10));

    /* AudioStreaming OUT Interface 1 (Alt 0 Zero-BW, Alt 1 PCM32, Alt 2 RAW_DATA DSD) */
    NUDDC_EXPECT_EQ(info.HasAsZeroBwAlt0, static_cast<uint8_t>(1));
    NUDDC_EXPECT_EQ(info.AsOutInterfaceNumber, static_cast<uint8_t>(1));
    NUDDC_EXPECT_EQ(info.AltCapCount, 2U);
    NUDDC_ASSERT_TRUE(info.PcmAltIndex == 0);
    NUDDC_ASSERT_TRUE(info.DsdRawAltIndex == 1);

    /* Alt 1: PCM 32-bit */
    const NUDDC_ALT_CAP& alt1 = info.AltCaps[info.PcmAltIndex];
    NUDDC_EXPECT_EQ(alt1.InterfaceNumber, static_cast<uint8_t>(1));
    NUDDC_EXPECT_EQ(alt1.AltSetting, static_cast<uint8_t>(1));
    NUDDC_EXPECT_EQ(alt1.FormatTag, static_cast<uint8_t>(NUDDC_FMT_PCM_S32LE));
    NUDDC_EXPECT_EQ(alt1.SubslotSize, static_cast<uint8_t>(4));
    NUDDC_EXPECT_EQ(alt1.BitResolution, static_cast<uint8_t>(32));
    NUDDC_EXPECT_EQ(alt1.OutEpAddress, static_cast<uint8_t>(0x01));
    NUDDC_EXPECT_EQ(alt1.OutMaxPacketSize, static_cast<uint16_t>(776));
    NUDDC_EXPECT_EQ(alt1.OutEpInterval, static_cast<uint8_t>(1));
    NUDDC_EXPECT_EQ(alt1.FbEpAddress, static_cast<uint8_t>(0x81));
    NUDDC_EXPECT_EQ(alt1.FbMaxPacketSize, static_cast<uint16_t>(4));
    NUDDC_EXPECT_EQ(alt1.FbEpInterval, static_cast<uint8_t>(4));
    NUDDC_EXPECT_EQ(alt1.LockDelayUnits, static_cast<uint8_t>(2));
    NUDDC_EXPECT_EQ(alt1.LockDelayValue, static_cast<uint16_t>(8));

    /* Alt 2: RAW_DATA Native DSD */
    const NUDDC_ALT_CAP& alt2 = info.AltCaps[info.DsdRawAltIndex];
    NUDDC_EXPECT_EQ(alt2.InterfaceNumber, static_cast<uint8_t>(1));
    NUDDC_EXPECT_EQ(alt2.AltSetting, static_cast<uint8_t>(2));
    NUDDC_EXPECT_EQ(alt2.FormatTag, static_cast<uint8_t>(NUDDC_FMT_DSD_U32_BE));
    NUDDC_EXPECT_EQ(alt2.SubslotSize, static_cast<uint8_t>(4));
    NUDDC_EXPECT_EQ(alt2.BitResolution, static_cast<uint8_t>(32));
    NUDDC_EXPECT_EQ(alt2.OutEpAddress, static_cast<uint8_t>(0x01));
    NUDDC_EXPECT_EQ(alt2.OutMaxPacketSize, static_cast<uint16_t>(776));
    NUDDC_EXPECT_EQ(alt2.OutEpInterval, static_cast<uint8_t>(1));
    NUDDC_EXPECT_EQ(alt2.FbEpAddress, static_cast<uint8_t>(0x81));
    NUDDC_EXPECT_EQ(alt2.FbMaxPacketSize, static_cast<uint16_t>(4));
    NUDDC_EXPECT_EQ(alt2.FbEpInterval, static_cast<uint8_t>(4));
    NUDDC_EXPECT_EQ(alt2.LockDelayUnits, static_cast<uint8_t>(2));
    NUDDC_EXPECT_EQ(alt2.LockDelayValue, static_cast<uint16_t>(8));

    /* Interface 2: DFU (detected for non-interference confirmation) */
    NUDDC_EXPECT_EQ(info.HasDfuInterface, static_cast<uint8_t>(1));
    NUDDC_EXPECT_EQ(info.DfuInterfaceNumber, static_cast<uint8_t>(2));
    NUDDC_EXPECT_EQ(info.DfuDetachTimeoutMs, static_cast<uint16_t>(250));
    NUDDC_EXPECT_EQ(info.DfuTransferSize, static_cast<uint16_t>(64));
    NUDDC_EXPECT_EQ(info.DfuBcdVersion, static_cast<uint16_t>(0x0110));
}

NUDDC_TEST(ParseDescriptorIgnoresTrailingBufferPadding) {
    std::vector<uint8_t> padded(260, 0xFF);
    std::memcpy(padded.data(), kRealNuDdcConfigDesc, sizeof(kRealNuDdcConfigDesc));

    NUDDC_UAC2_DESC_INFO info{};
    const NUDDC_DESC_PARSE_STATUS st =
        NuddcParseUac2ConfigDescriptor(padded.data(), static_cast<uint32_t>(padded.size()), &info);
    NUDDC_EXPECT_EQ(st, NUDDC_DESC_OK);
    NUDDC_EXPECT_EQ(info.TotalLength, static_cast<uint16_t>(231));
    NUDDC_EXPECT_EQ(info.ClockSourceId, static_cast<uint8_t>(41));
    NUDDC_EXPECT_EQ(info.DfuInterfaceNumber, static_cast<uint8_t>(2));
}

NUDDC_TEST(ParseDescriptorRejectsInvalidAndTruncatedInputs) {
    NUDDC_UAC2_DESC_INFO info{};

    /* Null pointers */
    NUDDC_EXPECT_EQ(NuddcParseUac2ConfigDescriptor(nullptr, 231U, &info),
                    NUDDC_DESC_ERR_INVALID_PARAM);
    NUDDC_EXPECT_EQ(NuddcParseUac2ConfigDescriptor(kRealNuDdcConfigDesc, 231U, nullptr),
                    NUDDC_DESC_ERR_INVALID_PARAM);

    /* Every single truncated prefix from 0 to 230 bytes must safely return TRUNCATED */
    const uint32_t fullLen = static_cast<uint32_t>(sizeof(kRealNuDdcConfigDesc));
    for (uint32_t truncLen = 0U; truncLen < fullLen; ++truncLen) {
        const NUDDC_DESC_PARSE_STATUS st =
            NuddcParseUac2ConfigDescriptor(kRealNuDdcConfigDesc, truncLen, &info);
        NUDDC_EXPECT_EQ(st, NUDDC_DESC_ERR_TRUNCATED);
    }

    /* Wrong descriptor type in header */
    std::vector<uint8_t> badType(kRealNuDdcConfigDesc, kRealNuDdcConfigDesc + sizeof(kRealNuDdcConfigDesc));
    badType[1] = 0x01; /* DEVICE instead of CONFIGURATION */
    NUDDC_EXPECT_EQ(NuddcParseUac2ConfigDescriptor(badType.data(), static_cast<uint32_t>(badType.size()), &info),
                    NUDDC_DESC_ERR_BAD_HEADER);

    /* Short config header length (< 9) */
    std::vector<uint8_t> badHdrLen(kRealNuDdcConfigDesc, kRealNuDdcConfigDesc + sizeof(kRealNuDdcConfigDesc));
    badHdrLen[0] = 7;
    NUDDC_EXPECT_EQ(NuddcParseUac2ConfigDescriptor(badHdrLen.data(), static_cast<uint32_t>(badHdrLen.size()), &info),
                    NUDDC_DESC_ERR_BAD_HEADER);

    /* wTotalLength smaller than bLength */
    std::vector<uint8_t> badTotalLen(kRealNuDdcConfigDesc, kRealNuDdcConfigDesc + sizeof(kRealNuDdcConfigDesc));
    badTotalLen[2] = 5;
    badTotalLen[3] = 0;
    NUDDC_EXPECT_EQ(NuddcParseUac2ConfigDescriptor(badTotalLen.data(), static_cast<uint32_t>(badTotalLen.size()), &info),
                    NUDDC_DESC_ERR_MALFORMED_LEN);
}

NUDDC_TEST(ParseDescriptorRejectsCorruptedInnerDescriptors) {
    NUDDC_UAC2_DESC_INFO info{};

    /* Zero-length inner descriptor (must not infinite-loop!) */
    std::vector<uint8_t> zeroInner(kRealNuDdcConfigDesc, kRealNuDdcConfigDesc + sizeof(kRealNuDdcConfigDesc));
    zeroInner[9] = 0;
    NUDDC_EXPECT_EQ(NuddcParseUac2ConfigDescriptor(zeroInner.data(), static_cast<uint32_t>(zeroInner.size()), &info),
                    NUDDC_DESC_ERR_MALFORMED_LEN);

    /* 1-byte inner descriptor */
    std::vector<uint8_t> oneInner(kRealNuDdcConfigDesc, kRealNuDdcConfigDesc + sizeof(kRealNuDdcConfigDesc));
    oneInner[9] = 1;
    NUDDC_EXPECT_EQ(NuddcParseUac2ConfigDescriptor(oneInner.data(), static_cast<uint32_t>(oneInner.size()), &info),
                    NUDDC_DESC_ERR_MALFORMED_LEN);

    /* Inner descriptor overrunning wTotalLength */
    std::vector<uint8_t> overrun(kRealNuDdcConfigDesc, kRealNuDdcConfigDesc + sizeof(kRealNuDdcConfigDesc));
    overrun[0xDE] = 20; /* Last DFU descriptor has only 9 bytes left */
    NUDDC_EXPECT_EQ(NuddcParseUac2ConfigDescriptor(overrun.data(), static_cast<uint32_t>(overrun.size()), &info),
                    NUDDC_DESC_ERR_TRUNCATED);

    /* Malformed short INTERFACE descriptor (len=5 < 9) */
    const uint8_t shortIf[] = {
        0x09, 0x02, 14, 0x00, 0x01, 0x01, 0x00, 0x80, 0xFA,
        0x05, 0x04, 0x00, 0x00, 0x00
    };
    NUDDC_EXPECT_EQ(NuddcParseUac2ConfigDescriptor(shortIf, static_cast<uint32_t>(sizeof(shortIf)), &info),
                    NUDDC_DESC_ERR_MALFORMED_LEN);

    /* Malformed short ENDPOINT descriptor inside active AS alt (len=5 < 7) */
    const uint8_t shortEp[] = {
        0x09, 0x02, 23, 0x00, 0x01, 0x01, 0x00, 0x80, 0xFA,
        0x09, 0x04, 0x01, 0x01, 0x01, 0x01, 0x02, 0x20, 0x00,
        0x05, 0x05, 0x01, 0x05, 0x08
    };
    NUDDC_EXPECT_EQ(NuddcParseUac2ConfigDescriptor(shortEp, static_cast<uint32_t>(sizeof(shortEp)), &info),
                    NUDDC_DESC_ERR_MALFORMED_LEN);

    /* Config without AudioControl interface */
    const uint8_t noAc[] = {
        0x09, 0x02, 18, 0x00, 0x01, 0x01, 0x00, 0x80, 0xFA,
        0x09, 0x04, 0x02, 0x00, 0x00, 0xFE, 0x01, 0x01, 0x0A
    };
    NUDDC_EXPECT_EQ(NuddcParseUac2ConfigDescriptor(noAc, static_cast<uint32_t>(sizeof(noAc)), &info),
                    NUDDC_DESC_ERR_NO_AUDIO_CTRL);

    /* AudioControl present, but no PCM playback Alt (truncate cleanly before Alt 1 at 0x6B) */
    std::vector<uint8_t> noPcm(kRealNuDdcConfigDesc, kRealNuDdcConfigDesc + 0x6B);
    noPcm[2] = static_cast<uint8_t>(noPcm.size() & 0xFFU);
    noPcm[3] = static_cast<uint8_t>((noPcm.size() >> 8) & 0xFFU);
    NUDDC_EXPECT_EQ(NuddcParseUac2ConfigDescriptor(noPcm.data(), static_cast<uint32_t>(noPcm.size()), &info),
                    NUDDC_DESC_ERR_NO_PLAYBACK_ALT);
}

NUDDC_TEST_MAIN("test_uac2_desc")
