/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * test_abi_layout.cpp - Verifies binary ABI sizes, 64B cache-line alignment,
 * exact field offsets (x86/x64 invariant), new Zero-Copy/Hampel/Telemetry/SIMD/
 * Compact-Ring constants, KS position layout mirror, IOCTL encodings, and GUID
 * constants declared in include/nuddc_abi.h (and kernel-only include/nuddc_ks_bus.h).
 */

#include "nuddc_abi.h"
#include "../driver/pacing_core.h"
#include "test_framework.h"

#include <cstddef>
#include <cstdint>
#include <set>

/* Compile-time verification for cache-line alignment and exact sizes */
static_assert(alignof(NUDDC_SHM_META) == 64, "NUDDC_SHM_META must be 64B aligned");
static_assert(alignof(NUDDC_SHM_PRODUCER) == 64, "NUDDC_SHM_PRODUCER must be 64B aligned");
static_assert(alignof(NUDDC_SHM_CONSUMER) == 64, "NUDDC_SHM_CONSUMER must be 64B aligned");
static_assert(alignof(NUDDC_SHM_LIVE_TELEM) == 64, "NUDDC_SHM_LIVE_TELEM must be 64B aligned");
static_assert(alignof(NUDDC_SHM_HEADER) == 64, "NUDDC_SHM_HEADER must be 64B aligned");

static_assert(sizeof(NUDDC_SHM_META) == 64, "NUDDC_SHM_META size");
static_assert(sizeof(NUDDC_SHM_PRODUCER) == 64, "NUDDC_SHM_PRODUCER size");
static_assert(sizeof(NUDDC_SHM_CONSUMER) == 64, "NUDDC_SHM_CONSUMER size");
static_assert(sizeof(NUDDC_SHM_LIVE_TELEM) == 64, "NUDDC_SHM_LIVE_TELEM size");
static_assert(sizeof(NUDDC_SHM_HEADER) == 4096, "NUDDC_SHM_HEADER size");

static_assert(sizeof(NUDDC_ALT_CAP) == 16, "NUDDC_ALT_CAP size");
static_assert(sizeof(NUDDC_CAPS_OUT) == 164, "NUDDC_CAPS_OUT size");
static_assert(sizeof(NUDDC_OPEN_STREAM_IN) == 16, "NUDDC_OPEN_STREAM_IN size");
static_assert(sizeof(NUDDC_OPEN_STREAM_OUT) == 24, "NUDDC_OPEN_STREAM_OUT size");
static_assert(sizeof(NUDDC_SET_FORMAT_IN) == 16, "NUDDC_SET_FORMAT_IN size");
static_assert(sizeof(NUDDC_TUNING_PARAMS) == 88, "NUDDC_TUNING_PARAMS size");
static_assert(sizeof(NUDDC_STATS_IN) == 4, "NUDDC_STATS_IN size");
static_assert(sizeof(NUDDC_TELEMETRY_LEASE_IN) == 4, "NUDDC_TELEMETRY_LEASE_IN size");
static_assert(IOCTL_NUDDC_SET_TELEMETRY_LEASE == 0x8000601CU, "IOCTL_NUDDC_SET_TELEMETRY_LEASE must match C# P/Invoke");
static_assert(sizeof(NUDDC_ASIO_INFO_OUT) == 48, "NUDDC_ASIO_INFO_OUT size");
static_assert(IOCTL_NUDDC_GET_ASIO_INFO == 0x80006020U, "IOCTL_NUDDC_GET_ASIO_INFO encoding");
static_assert(sizeof(NUDDC_STATS_OUT) == 232, "NUDDC_STATS_OUT size");
static_assert(offsetof(NUDDC_STATS_OUT, StreamOwner) == 12, "NUDDC_STATS_OUT.StreamOwner offset");

/*
 * include/nuddc_ks_bus.h is kernel-only (#ifndef _KERNEL_MODE #error + <ntddk.h>)
 * and already enforces live NUDDC_STATIC_ASSERT checks in both nuddc_drv.sys and
 * nuddc_ks.sys. Mirror NUDDC_KS_POSITION here to verify the identical 48B scalar
 * layout (StreamError @ 42, Reserved0 @ 43, Reserved1 @ 44, no /GS array) in CTest.
 */
struct NuddcKsPositionAbiMirror {
    uint64_t PlayByteOffset;
    uint64_t WriteByteOffset;
    uint64_t CompletedFrames;
    uint64_t CompletedPackets;
    uint64_t LastCompletedQpcTicks;
    uint8_t  HardwarePresent;
    uint8_t  IsRunning;
    uint8_t  StreamError;
    uint8_t  Reserved0;
    uint32_t Reserved1;
};
static_assert(sizeof(NuddcKsPositionAbiMirror) == 48, "NUDDC_KS_POSITION must be 48B");
static_assert(offsetof(NuddcKsPositionAbiMirror, StreamError) == 42, "NUDDC_KS_POSITION.StreamError offset must be 42");
static_assert(offsetof(NuddcKsPositionAbiMirror, Reserved0) == 43, "NUDDC_KS_POSITION.Reserved0 offset must be 43");
static_assert(offsetof(NuddcKsPositionAbiMirror, Reserved1) == 44, "NUDDC_KS_POSITION.Reserved1 offset must be 44");

NUDDC_TEST(ShmCacheLineIsolationAndOffsets) {
    /* Cache-line separation inside Page 0 */
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_HEADER, Meta), static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_HEADER, Producer), static_cast<size_t>(64));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_HEADER, Consumer), static_cast<size_t>(128));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_HEADER, LiveTelem), static_cast<size_t>(192));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_HEADER, PadToPage), static_cast<size_t>(256));

    /* NUDDC_SHM_META fields */
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_META, Magic), static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_META, AbiVersion), static_cast<size_t>(4));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_META, RingCapacityFrames), static_cast<size_t>(8));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_META, RingMask), static_cast<size_t>(12));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_META, FrameStrideBytes), static_cast<size_t>(16));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_META, SampleRateHz), static_cast<size_t>(20));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_META, FormatTag), static_cast<size_t>(24));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_META, AsioBufferFrames), static_cast<size_t>(28));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_META, SilenceWord), static_cast<size_t>(32));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_META, Channels), static_cast<size_t>(36));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_META, QpcFrequencyHz), static_cast<size_t>(40));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_META, Reserved), static_cast<size_t>(48));

    /* NUDDC_SHM_PRODUCER fields (64B maintained, Dekker WAITING flag added) */
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_PRODUCER, WriteFrameIndex), static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_PRODUCER, ProducerBlocksDone), static_cast<size_t>(8));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_PRODUCER, ProducerFlags), static_cast<size_t>(16));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_PRODUCER, NotifyThreshold), static_cast<size_t>(20));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_PRODUCER, ActiveAsioCpuIndex), static_cast<size_t>(24));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_PRODUCER, Reserved0), static_cast<size_t>(28));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_PRODUCER, Reserved), static_cast<size_t>(32));

    /* NUDDC_SHM_CONSUMER fields (64B maintained: RequestedSimdMode@44, SubmittedFrameIndex@48, TimingSeq@56, ActiveQueueCount@60) */
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_CONSUMER, ReadFrameIndex), static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_CONSUMER, PresentedFrames), static_cast<size_t>(8));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_CONSUMER, LastDpcQpcTicks), static_cast<size_t>(16));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_CONSUMER, StreamState), static_cast<size_t>(24));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_CONSUMER, XrunCount), static_cast<size_t>(28));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_CONSUMER, ActiveUrbMs), static_cast<size_t>(32));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_CONSUMER, ActiveTuningGen), static_cast<size_t>(36));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_CONSUMER, RequestedAsioCpu), static_cast<size_t>(40));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_CONSUMER, RequestedSimdMode), static_cast<size_t>(44));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_CONSUMER, SubmittedFrameIndex), static_cast<size_t>(48));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_CONSUMER, TimingSeq), static_cast<size_t>(56));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_CONSUMER, ActiveQueueCount), static_cast<size_t>(60));

    /* NUDDC_SHM_LIVE_TELEM fields */
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_LIVE_TELEM, FbLast16_16), static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_LIVE_TELEM, FbInCapture), static_cast<size_t>(4));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_LIVE_TELEM, FbSmoothed32_32), static_cast<size_t>(8));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_LIVE_TELEM, DpcLastUs), static_cast<size_t>(16));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_LIVE_TELEM, DpcMaxUs), static_cast<size_t>(20));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_LIVE_TELEM, RingFillFrames), static_cast<size_t>(24));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_LIVE_TELEM, DroppedPackets), static_cast<size_t>(28));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SHM_LIVE_TELEM, Reserved), static_cast<size_t>(32));
}

NUDDC_TEST(ShmRingGeometryAndFlags) {
    NUDDC_EXPECT_EQ(NUDDC_ABI_MAGIC, 0x4344554EU);
    NUDDC_EXPECT_EQ(NUDDC_ABI_VERSION, 0x00010000U);
    NUDDC_EXPECT_EQ(NUDDC_SHM_HEADER_BYTES, 4096U);
    NUDDC_EXPECT_EQ(NUDDC_RING_CAPACITY_FRAMES, 65536U);
    NUDDC_EXPECT_EQ((NUDDC_RING_CAPACITY_FRAMES & NUDDC_RING_MASK), 0U);
    NUDDC_EXPECT_EQ(NUDDC_RING_MASK, 65535U);
    NUDDC_EXPECT_EQ(NUDDC_FRAME_STRIDE_BYTES, 8U);
    NUDDC_EXPECT_EQ(NUDDC_RING_DATA_BYTES, 524288U);
    NUDDC_EXPECT_EQ(NUDDC_SHM_TOTAL_BYTES, 528384U);
    NUDDC_EXPECT_EQ(NUDDC_SHM_TOTAL_BYTES % 4096U, 0U);

    /* Producer flags & SET_FORMAT opt-in flags */
    NUDDC_EXPECT_EQ(NUDDC_PROD_FLAG_PRIMED, (1U << 0));
    NUDDC_EXPECT_EQ(NUDDC_PROD_FLAG_MUTE_REQUEST, (1U << 1));
    NUDDC_EXPECT_EQ(NUDDC_PROD_FLAG_WAITING, (1U << 2));
    NUDDC_EXPECT_EQ(NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE, (1U << 3));
    NUDDC_EXPECT_EQ(NUDDC_SET_FORMAT_FLAG_COMPACT_RING, (1U << 0));

    /* Feature, owner, clamp, DMA, ExtFlags, and mode enum constants */
    NUDDC_EXPECT_EQ(NUDDC_FEAT_V1_PCM_384K_MAX, (1U << 0));
    NUDDC_EXPECT_EQ(NUDDC_FEAT_DSD_RAW_ALT_DETECTED, (1U << 1));
    NUDDC_EXPECT_EQ(NUDDC_FEAT_WASAPI_CHILD_ENABLED, (1U << 2));
    NUDDC_EXPECT_EQ(NUDDC_FEAT_WASAPI_KS_CONNECTED, (1U << 3));
    NUDDC_EXPECT_EQ(NUDDC_FEAT_CHAINED_MDLS_SUPPORTED, (1U << 4));

    NUDDC_EXPECT_EQ(static_cast<uint32_t>(NUDDC_OWNER_NONE), 0U);
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(NUDDC_OWNER_ASIO), 1U);
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(NUDDC_OWNER_WASAPI), 2U);

    NUDDC_EXPECT_EQ(NUDDC_ASIO_MIN_BUFFER_FRAMES, 64U);
    NUDDC_EXPECT_EQ(NUDDC_ASIO_MAX_BUFFER_FRAMES, 8192U);
    NUDDC_EXPECT_EQ(NUDDC_ASIO_BUFFER_GRANULARITY, 8U);
    NUDDC_EXPECT_EQ(NUDDC_PREF_BUF_AUTO, 0U);
    NUDDC_EXPECT_EQ(NUDDC_PREF_BUF_HARMONIC, 1U);
    NUDDC_EXPECT_EQ(NUDDC_PREF_BUF_HARMONIC_LONG, 2U);
    NUDDC_EXPECT_EQ(NUDDC_MAX_URB_MS, 16U);
    NUDDC_EXPECT_EQ(NUDDC_MAX_PREROLL_MS, 500U);
    NUDDC_EXPECT_EQ(NUDDC_DEFAULT_PREROLL_MS, 40U);
    NUDDC_EXPECT_EQ(NUDDC_MAX_WASAPI_EXCL_PREROLL_MS, 200U);
    NUDDC_EXPECT_EQ(NUDDC_FB_URB_MS_AUTO, 0U);
    NUDDC_EXPECT_EQ(NUDDC_MIN_FB_URB_MS, 4U);
    NUDDC_EXPECT_EQ(NUDDC_MAX_FB_URB_MS, 16U);
    NUDDC_EXPECT_EQ(NUDDC_MAX_IIR_SHIFT_K, 7U);
    NUDDC_EXPECT_EQ(NUDDC_CLAMP_FB_URB_MS, (1U << 6));
    NUDDC_EXPECT_EQ(NUDDC_CLAMP_WAVERT_BUFFER, (1U << 7));
    NUDDC_EXPECT_EQ(NUDDC_CLAMP_PREROLL_MS, (1U << 8));
    NUDDC_EXPECT_EQ(NUDDC_CLAMP_PACING_MODE, (1U << 9));
    NUDDC_EXPECT_EQ(NUDDC_CLAMP_ZERO_COPY, (1U << 10));
    NUDDC_EXPECT_EQ(NUDDC_DMA_FLAG_SHM_CONTIGUOUS, (1U << 0));
    NUDDC_EXPECT_EQ(NUDDC_DMA_FLAG_OUT_CONTIGUOUS, (1U << 1));
    NUDDC_EXPECT_EQ(NUDDC_DMA_FLAG_WASAPI_CONTIGUOUS, (1U << 2));
    NUDDC_EXPECT_EQ(NUDDC_DMA_FLAG_SHM_BELOW_4GB, (1U << 3));
    NUDDC_EXPECT_EQ(NUDDC_DMA_FLAG_OUT_BELOW_4GB, (1U << 4));
    NUDDC_EXPECT_EQ(NUDDC_DMA_FLAG_WASAPI_BELOW_4GB, (1U << 5));
    NUDDC_EXPECT_EQ(NUDDC_DMA_FLAG_FB_BELOW_4GB, (1U << 6));
    NUDDC_EXPECT_EQ(NUDDC_DMA_FLAG_WASAPI_NO_64K_SPLIT, (1U << 7));
    NUDDC_EXPECT_EQ(NUDDC_EXT_REQ_MASK, 0x00FFU);
    NUDDC_EXPECT_EQ(NUDDC_EXT_REQ_FB_SPARSE_1PKT, (1U << 0));
    NUDDC_EXPECT_EQ(NUDDC_EXT_REQ_CHAINED_MDL, (1U << 1));
    NUDDC_EXPECT_EQ(NUDDC_EXT_REQ_PPM_CACHE, (1U << 2));
    NUDDC_EXPECT_EQ(NUDDC_EXT_REQ_PREROLL_EXPLICIT, (1U << 3));
    NUDDC_EXPECT_EQ(NUDDC_EXT_REQ_BATCH_SHIFT, 6U);
    NUDDC_EXPECT_EQ(NUDDC_EXT_REQ_BATCH_MASK, 0x00C0U);
    NUDDC_EXPECT_EQ(NUDDC_EXT_REQ_DEFAULT_MASK, 0x0007U);
    NUDDC_EXPECT_EQ(NUDDC_EXT_REQ_LIVE_MASK, 0x00C7U);
    NUDDC_EXPECT_EQ(NUDDC_EXT_REQ_PERSIST_MASK, 0x00C7U);
    NUDDC_EXPECT_EQ(NUDDC_EXT_STAT_MASK, 0xFF00U);
    NUDDC_EXPECT_EQ(NUDDC_EXT_STAT_FB_SPARSE_ACTIVE, (1U << 8));
    NUDDC_EXPECT_EQ(NUDDC_EXT_STAT_FB_SPARSE_FALLBACK, (1U << 9));
    NUDDC_EXPECT_EQ(NUDDC_EXT_STAT_CHAINED_MDL_ACTIVE, (1U << 10));
    NUDDC_EXPECT_EQ(NUDDC_EXT_STAT_CHAINED_MDL_FALLBACK, (1U << 11));
    NUDDC_EXPECT_EQ(NUDDC_EXT_STAT_PPM_CACHE_HIT, (1U << 12));
    NUDDC_EXPECT_EQ(NUDDC_EXT_STAT_CRYSTAL_LOCKED, (1U << 13));
    NUDDC_EXPECT_EQ(NUDDC_EXT_STAT_TYPE2_ACTIVE, (1U << 14));
    NUDDC_EXPECT_EQ(NUDDC_EXT_STAT_TELEM_LEASE_ACTIVE, (1U << 15));
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(NUDDC_STATE_SUSPENDED), 6U);
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(NUDDC_FB_FILTER_LEGACY_1ST), 0U);
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(NUDDC_FB_FILTER_ULTRAPURE_2), 1U);
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(NUDDC_SIMD_SSE2), 0U);
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(NUDDC_SIMD_AVX2), 1U);
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(NUDDC_SIMD_SSE2_NT), 2U);
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(NUDDC_SIMD_NOSIMD), 3U);
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(NUDDC_SIMD_NOSIMD_NT), 4U);
    NUDDC_EXPECT_EQ(NUDDC_ASIO_BATCH_CODE_TO_MULT(NUDDC_ASIO_BATCH_1X), 1U);
    NUDDC_EXPECT_EQ(NUDDC_ASIO_BATCH_CODE_TO_MULT(NUDDC_ASIO_BATCH_2X), 2U);
    NUDDC_EXPECT_EQ(NUDDC_ASIO_BATCH_CODE_TO_MULT(NUDDC_ASIO_BATCH_4X), 4U);
    NUDDC_EXPECT_EQ(NUDDC_ASIO_BATCH_CODE_TO_MULT(NUDDC_ASIO_BATCH_8X), 8U);
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(NUDDC_TELEM_SILENT), 0U);
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(NUDDC_TELEM_FULL), 1U);

    /* Packed RequestedSimdMode & ExtFlags roundtrip + 100% backward compat when batch==0 */
    for (uint32_t simd = 0U; simd <= NUDDC_SIMD_NOSIMD_NT; ++simd) {
        NUDDC_EXPECT_EQ(NUDDC_SHM_PACK_ASIO_MODE(simd, 0U), simd);
        for (uint32_t batch = 0U; batch <= NUDDC_ASIO_BATCH_8X; ++batch) {
            const uint32_t packed = NUDDC_SHM_PACK_ASIO_MODE(simd, batch);
            NUDDC_EXPECT_EQ(NUDDC_SHM_UNPACK_SIMD_MODE(packed), simd);
            NUDDC_EXPECT_EQ(NUDDC_SHM_UNPACK_BATCH_CODE(packed), batch);

            uint16_t ext = static_cast<uint16_t>(NUDDC_EXT_REQ_DEFAULT_MASK);
            ext = NUDDC_EXT_SET_BATCH_CODE(ext, batch);
            NUDDC_EXPECT_EQ(NUDDC_EXT_GET_BATCH_CODE(ext), batch);
            NUDDC_EXPECT_EQ(static_cast<uint32_t>(ext & NUDDC_EXT_REQ_DEFAULT_MASK),
                            static_cast<uint32_t>(NUDDC_EXT_REQ_DEFAULT_MASK));
        }
    }

    alignas(64) uint8_t dummy[NUDDC_SHM_HEADER_BYTES + 64]{};
    auto* hdr = reinterpret_cast<NUDDC_SHM_HEADER*>(dummy);
    NUDDC_EXPECT_EQ(NUDDC_SHM_RING_BYTES(hdr), dummy + 4096);
    NUDDC_EXPECT_EQ(reinterpret_cast<uint8_t*>(NUDDC_SHM_RING_FRAMES_S32(hdr)), dummy + 4096);
}

NUDDC_TEST(IoctlPayloadOffsets) {
    /* NUDDC_ALT_CAP */
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ALT_CAP, InterfaceNumber), static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ALT_CAP, AltSetting), static_cast<size_t>(1));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ALT_CAP, FormatTag), static_cast<size_t>(2));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ALT_CAP, SubslotSize), static_cast<size_t>(3));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ALT_CAP, BitResolution), static_cast<size_t>(4));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ALT_CAP, OutEpAddress), static_cast<size_t>(5));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ALT_CAP, OutEpInterval), static_cast<size_t>(6));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ALT_CAP, FbEpAddress), static_cast<size_t>(7));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ALT_CAP, OutMaxPacketSize), static_cast<size_t>(8));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ALT_CAP, FbEpInterval), static_cast<size_t>(10));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ALT_CAP, LockDelayUnits), static_cast<size_t>(11));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ALT_CAP, FbMaxPacketSize), static_cast<size_t>(12));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ALT_CAP, LockDelayValue), static_cast<size_t>(14));

    /* NUDDC_CAPS_OUT */
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, AbiVersion), static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, VendorId), static_cast<size_t>(4));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, ProductId), static_cast<size_t>(6));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, BcdDevice), static_cast<size_t>(8));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, AcInterfaceNumber), static_cast<size_t>(10));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, ClockSourceId), static_cast<size_t>(11));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, ClockSelectorId), static_cast<size_t>(12));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, FeatureUnitId), static_cast<size_t>(13));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, DfuInterfaceNumber), static_cast<size_t>(14));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, FuInitNormalized), static_cast<size_t>(15));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, SupportedRatesMask), static_cast<size_t>(16));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, AltCapCount), static_cast<size_t>(20));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, AltCaps), static_cast<size_t>(24));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, FeaturesFlags), static_cast<size_t>(152));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_CAPS_OUT, Reserved), static_cast<size_t>(156));

    /* NUDDC_OPEN_STREAM_IN / OUT & SET_FORMAT_IN */
    NUDDC_EXPECT_EQ(offsetof(NUDDC_OPEN_STREAM_IN, NotifyEventHandle), static_cast<size_t>(8));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_OPEN_STREAM_OUT, ShmUserVa), static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_OPEN_STREAM_OUT, ShmTotalBytes), static_cast<size_t>(8));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_OPEN_STREAM_OUT, RingOffsetBytes), static_cast<size_t>(12));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_OPEN_STREAM_OUT, RingCapacityFrames), static_cast<size_t>(16));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SET_FORMAT_IN, AsioBufferFrames), static_cast<size_t>(8));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_SET_FORMAT_IN, Flags), static_cast<size_t>(12));

    /* NUDDC_KS_POSITION ABI layout mirror (48B, StreamError @ 42, Reserved0 @ 43, Reserved1 @ 44) */
    NUDDC_EXPECT_EQ(sizeof(NuddcKsPositionAbiMirror), static_cast<size_t>(48));
    NUDDC_EXPECT_EQ(offsetof(NuddcKsPositionAbiMirror, PlayByteOffset), static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(offsetof(NuddcKsPositionAbiMirror, WriteByteOffset), static_cast<size_t>(8));
    NUDDC_EXPECT_EQ(offsetof(NuddcKsPositionAbiMirror, CompletedFrames), static_cast<size_t>(16));
    NUDDC_EXPECT_EQ(offsetof(NuddcKsPositionAbiMirror, CompletedPackets), static_cast<size_t>(24));
    NUDDC_EXPECT_EQ(offsetof(NuddcKsPositionAbiMirror, LastCompletedQpcTicks), static_cast<size_t>(32));
    NUDDC_EXPECT_EQ(offsetof(NuddcKsPositionAbiMirror, HardwarePresent), static_cast<size_t>(40));
    NUDDC_EXPECT_EQ(offsetof(NuddcKsPositionAbiMirror, IsRunning), static_cast<size_t>(41));
    NUDDC_EXPECT_EQ(offsetof(NuddcKsPositionAbiMirror, StreamError), static_cast<size_t>(42));
    NUDDC_EXPECT_EQ(offsetof(NuddcKsPositionAbiMirror, Reserved0), static_cast<size_t>(43));
    NUDDC_EXPECT_EQ(offsetof(NuddcKsPositionAbiMirror, Reserved1), static_cast<size_t>(44));

    /* NUDDC_TUNING_PARAMS (88B, 8-byte aligned, zero implicit padding) */
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, UrbMs), static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, UrbQueueCount), static_cast<size_t>(4));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, PacingMode), static_cast<size_t>(8));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, FeedbackCaptureFrames), static_cast<size_t>(12));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, FeedbackIirShiftK), static_cast<size_t>(16));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, StartMode), static_cast<size_t>(20));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, StartMarginFrames), static_cast<size_t>(24));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, DebugEp0PollMs), static_cast<size_t>(28));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, TargetAsioCpuIndex), static_cast<size_t>(32));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, ZeroCopyMode), static_cast<size_t>(36));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, FbUrbMs), static_cast<size_t>(40));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, FbPhaseAlign), static_cast<size_t>(44));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, FeedbackFilterMode), static_cast<size_t>(48));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, AsioSimdMode), static_cast<size_t>(52));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, TelemetryMode), static_cast<size_t>(56));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, EffectiveUrbMs), static_cast<size_t>(60));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, EffectiveQueueCount), static_cast<size_t>(64));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, EffectiveIirShiftK), static_cast<size_t>(68));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, EffectiveFbUrbMs), static_cast<size_t>(72));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, ClampedFlags), static_cast<size_t>(76));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, TuningGeneration), static_cast<size_t>(80));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, RateChangePrerollMs), static_cast<size_t>(84));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_TUNING_PARAMS, ExtFlags), static_cast<size_t>(86));
    NUDDC_EXPECT_EQ(sizeof(NUDDC_TUNING_PARAMS) % 8U, static_cast<size_t>(0));

    /* NUDDC_ASIO_INFO_OUT (48B, 8-byte aligned, x86/x64 invariant) */
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ASIO_INFO_OUT, Flags), static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ASIO_INFO_OUT, ActiveAsioCpuIndex), static_cast<size_t>(4));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ASIO_INFO_OUT, RequestedAsioCpu), static_cast<size_t>(8));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ASIO_INFO_OUT, AsioBufferFrames), static_cast<size_t>(12));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ASIO_INFO_OUT, RingCapacityFrames), static_cast<size_t>(16));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ASIO_INFO_OUT, SampleRateHz), static_cast<size_t>(20));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ASIO_INFO_OUT, NotifyThresholdFrames), static_cast<size_t>(24));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ASIO_INFO_OUT, EffectiveUrbMs), static_cast<size_t>(28));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ASIO_INFO_OUT, EffectiveQueueCount), static_cast<size_t>(32));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ASIO_INFO_OUT, RequestedSimdMode), static_cast<size_t>(36));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_ASIO_INFO_OUT, ProducerBlocksDone), static_cast<size_t>(40));
    NUDDC_EXPECT_EQ(sizeof(NUDDC_ASIO_INFO_OUT) % 8U, static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(NUDDC_ASIO_INFO_FLAG_SHM_MAPPED, (1U << 0));
    NUDDC_EXPECT_EQ(NUDDC_ASIO_INFO_FLAG_FORMAT_READY, (1U << 1));
    NUDDC_EXPECT_EQ(NUDDC_ASIO_INFO_FLAG_ACTIVE_OWNER, (1U << 2));
    NUDDC_EXPECT_EQ(NUDDC_ASIO_INFO_FLAG_PRIMED, (1U << 3));
    NUDDC_EXPECT_EQ(NUDDC_ASIO_INFO_FLAG_WAITING, (1U << 4));
    NUDDC_EXPECT_EQ(NUDDC_ASIO_INFO_FLAG_NO_MMCSS_ACTIVE, (1U << 5));

    /* NUDDC_STATS_OUT (232B, 8-byte aligned; StreamOwner promoted at offset 12) */
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, StreamState), static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, SampleRateHz), static_cast<size_t>(4));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, FormatTag), static_cast<size_t>(8));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, StreamOwner), static_cast<size_t>(12));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, TotalFramesSent), static_cast<size_t>(16));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, TotalPacketsSent), static_cast<size_t>(24));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, RingUnderrunCount), static_cast<size_t>(32));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, FeedbackValidCount), static_cast<size_t>(48));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, FbMin16_16), static_cast<size_t>(64));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, FbSmoothed32_32), static_cast<size_t>(80));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, DpcCount), static_cast<size_t>(88));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, DpcLastUs), static_cast<size_t>(96));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, Ep0DebugPollsSent), static_cast<size_t>(116));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, ZeroCopyUrbCount), static_cast<size_t>(120));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, CopyFallbackUrbCount), static_cast<size_t>(128));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, FeedbackSpikeRejectedCount), static_cast<size_t>(136));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, ContiguousDmaFlags), static_cast<size_t>(140));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_STATS_OUT, CurrentTuning), static_cast<size_t>(144));
    NUDDC_EXPECT_EQ(sizeof(NUDDC_STATS_OUT) % 8U, static_cast<size_t>(0));
}

NUDDC_TEST(IoctlCodesAndGuidConsistency) {
    const uint32_t codes[] = {
        IOCTL_NUDDC_GET_CAPS,
        IOCTL_NUDDC_OPEN_STREAM,
        IOCTL_NUDDC_SET_FORMAT,
        IOCTL_NUDDC_START,
        IOCTL_NUDDC_STOP,
        IOCTL_NUDDC_SET_TUNING_LIVE,
        IOCTL_NUDDC_GET_STATS,
        IOCTL_NUDDC_SET_TELEMETRY_LEASE,
        IOCTL_NUDDC_GET_ASIO_INFO
    };

    std::set<uint32_t> uniqueCodes;
    for (uint32_t code : codes) {
        uniqueCodes.insert(code);
        /* All IOCTLs must use METHOD_BUFFERED (0) and FILE_DEVICE_NUDDC (0x8000) */
        NUDDC_EXPECT_EQ((code & 0x3U), static_cast<uint32_t>(METHOD_BUFFERED));
        NUDDC_EXPECT_EQ(((code >> 16) & 0xFFFFU), FILE_DEVICE_NUDDC);
    }
    NUDDC_EXPECT_EQ(uniqueCodes.size(), static_cast<size_t>(9));

    /* Device interface GUID {6E3D7A41-9B12-4F8C-A310-20B130660001} */
    const GUID g = NUDDC_DEVINTERFACE_GUID_INIT;
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(g.Data1), 0x6E3D7A41U);
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(g.Data2), 0x9B12U);
    NUDDC_EXPECT_EQ(static_cast<uint32_t>(g.Data3), 0x4F8CU);
    NUDDC_EXPECT_EQ(g.Data4[0], static_cast<uint8_t>(0xA3));
    NUDDC_EXPECT_EQ(g.Data4[1], static_cast<uint8_t>(0x10));
    NUDDC_EXPECT_EQ(g.Data4[2], static_cast<uint8_t>(0x20));
    NUDDC_EXPECT_EQ(g.Data4[3], static_cast<uint8_t>(0xB1));
    NUDDC_EXPECT_EQ(g.Data4[4], static_cast<uint8_t>(0x30));
    NUDDC_EXPECT_EQ(g.Data4[5], static_cast<uint8_t>(0x66));
    NUDDC_EXPECT_EQ(g.Data4[6], static_cast<uint8_t>(0x00));
    NUDDC_EXPECT_EQ(g.Data4[7], static_cast<uint8_t>(0x01));
}

NUDDC_TEST(V123_K2P1PacingStateLayoutInvariants) {
    /* Verify 224B RO/Hot-RW cache-line layout of NUDDC_PACING_STATE (kernel Hot + 0x718) */
    NUDDC_EXPECT_EQ(sizeof(NUDDC_PACING_STATE), static_cast<size_t>(224));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, MaxFramesPerMicroframe), static_cast<size_t>(0));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, SampleRateHz), static_cast<size_t>(4));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, SeedVerifyThresh16_48), static_cast<size_t>(40));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, CaptureCount), static_cast<size_t>(103));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, FastMon_16_48), static_cast<size_t>(104));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, FeedbackValidCount), static_cast<size_t>(168));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, ReservedTailPad), static_cast<size_t>(200));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, Rate32_32), static_cast<size_t>(208));
    NUDDC_EXPECT_EQ(offsetof(NUDDC_PACING_STATE, PhaseAcc32_32), static_cast<size_t>(216));
}

NUDDC_TEST_MAIN("test_abi_layout")
