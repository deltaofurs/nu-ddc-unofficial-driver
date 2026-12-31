// SPDX-License-Identifier: GPL-3.0-only
// WATERFALL NU-DDC Minimal ASIO 2.2 Driver
// Non-interleaved int32_t -> interleaved int32_t[2] SIMD ring writer & v2 DSD packer I/F

#pragma once

#include <cstdint>

namespace nuddc::asio {

enum class SimdLevel : uint32_t {
    Scalar = 0,
    Sse2   = 1,
    Avx2   = 2,
};

// Writes `frameCount` stereo frames from non-interleaved `ch0` (L) and `ch1` (R)
// into contiguous interleaved `dstInterleaved` (L0, R0, L1, R1, ...).
// Either `ch0` or `ch1` may be nullptr (treated as silence = 0).
using StereoInterleaveFn = void (*)(int32_t* dstInterleaved,
                                    const int32_t* ch0,
                                    const int32_t* ch1,
                                    uint32_t frameCount) noexcept;

// Runtime CPUID + OSXSAVE/XGETBV capability detection.
SimdLevel DetectSimdLevel() noexcept;

// Cached maximum SIMD level supported by the current CPU + OS.
SimdLevel GetMaxSupportedSimdLevel() noexcept;

// Returns the PCM S32LE interleave kernel for the requested SIMD level.
StereoInterleaveFn SelectPcmS32Interleaver(SimdLevel level) noexcept;

// Resolves the PCM S32LE interleave kernel for a live-requested ABI SIMD mode
// (0 = SSE2 temporal, 1 = AVX2, 2 = SSE2_NT non-temporal default, 3 = NOSIMD pure integer GPR,
//  4 = NOSIMD_NT pure integer GPR MOVNTI + SFENCE), safely falling back if unsupported.
StereoInterleaveFn ResolvePcmS32InterleaverForMode(uint32_t requestedSimdMode) noexcept;

// Concrete PCM S32LE interleave kernels.
// InterleavePcmS32_Avx2 is compiled in its own TU (interleave_avx2.cpp) with /arch:AVX2
// so non-AVX2 hosts can safely load the DLL and fall back to SSE2 or Scalar.
#if !(defined(NUDDC_ASIO_DLL_BUILD) && defined(_M_X64))
void InterleavePcmS32_Scalar(int32_t* dstInterleaved,
                             const int32_t* ch0,
                             const int32_t* ch1,
                             uint32_t frameCount) noexcept;
#endif

void InterleavePcmS32_Sse2(int32_t* dstInterleaved,
                           const int32_t* ch0,
                           const int32_t* ch1,
                           uint32_t frameCount) noexcept;

void NuddcInterleavePcmS32Sse2Nt(int32_t* dstInterleaved,
                                 const int32_t* ch0,
                                 const int32_t* ch1,
                                 uint32_t frameCount) noexcept;

// True 0-SIMD pure-integer GPR stereo interleaver (0 XMM/YMM/ZMM, 0 CRT memcpy/memset).
void NuddcInterleavePcmS32NoSimd(int32_t* dstInterleaved,
                                 const int32_t* ch0,
                                 const int32_t* ch1,
                                 uint32_t frameCount) noexcept;

// True 0-SIMD pure-integer GPR non-temporal MOVNTI + SFENCE stereo interleaver
// (0 XMM/YMM/ZMM, 0 CRT memcpy/memset; safe alignment fallback to NuddcInterleavePcmS32NoSimd).
void NuddcInterleavePcmS32NoSimdNt(int32_t* dstInterleaved,
                                   const int32_t* ch0,
                                   const int32_t* ch1,
                                   uint32_t frameCount) noexcept;

void InterleavePcmS32_Avx2(int32_t* dstInterleaved,
                           const int32_t* ch0,
                           const int32_t* ch1,
                           uint32_t frameCount) noexcept;

// Hot-path unchecked circular SPSC ring writer.
// Caller MUST guarantee once at startup: fn != nullptr, ringBase != nullptr,
// ringCapacityFrames is a non-zero power of 2, and 0 < frameCount <= ringCapacityFrames.
void WriteInterleavedToRingUnchecked(StereoInterleaveFn fn,
                                     int32_t* ringBase,
                                     uint32_t ringCapacityFrames,
                                     uint64_t writeFrameIndex,
                                     const int32_t* ch0,
                                     const int32_t* ch1,
                                     uint32_t frameCount) noexcept;

// Writes `frameCount` stereo frames directly into a power-of-two circular SPSC ring buffer,
// splitting across the wrap-around boundary into at most two contiguous SIMD calls.
void WriteInterleavedToRing(StereoInterleaveFn fn,
                            int32_t* ringBase,
                            uint32_t ringCapacityFrames,
                            uint64_t writeFrameIndex,
                            const int32_t* ch0,
                            const int32_t* ch1,
                            uint32_t frameCount) noexcept;

// Mode-aware silence ring writer (NUDDC_SIMD_NOSIMD uses rep stosq/stosd with 0 XMM/YMM,
// NUDDC_SIMD_NOSIMD_NT uses pure-integer MOVNTI + SFENCE with 0 XMM/YMM,
// NUDDC_SIMD_SSE2_NT uses MOVNTDQ + SFENCE, otherwise temporal SSE2).
void WriteSilenceToRingForMode(int32_t* ringBase,
                               uint32_t ringCapacityFrames,
                               uint64_t writeFrameIndex,
                               uint32_t frameCount,
                               uint32_t silenceWord,
                               uint32_t simdMode) noexcept;

// =========================================================================
// [v2 Reserved] Native DSD (IF 1 Alt 2, TYPE_I_RAW_DATA) Packer Interface
// =========================================================================
// Packs 4 bytes (32 1-bit DSD samples) per channel into interleaved 32-bit stereo
// USB frames matching XMOS XU208 Native DSD wire format (DSD_U32_BE / DSD_U32_LE).
using DsdPackFn = void (*)(uint32_t* dstInterleaved,
                           const uint8_t* ch0Bytes,
                           const uint8_t* ch1Bytes,
                           uint32_t word32Frames) noexcept;

void PackDsdU32Be_Scalar(uint32_t* dstInterleaved,
                         const uint8_t* ch0Bytes,
                         const uint8_t* ch1Bytes,
                         uint32_t word32Frames) noexcept;

void PackDsdU32Le_Scalar(uint32_t* dstInterleaved,
                         const uint8_t* ch0Bytes,
                         const uint8_t* ch1Bytes,
                         uint32_t word32Frames) noexcept;

} // namespace nuddc::asio
