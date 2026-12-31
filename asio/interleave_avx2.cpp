// SPDX-License-Identifier: GPL-3.0-only
// WATERFALL NU-DDC Minimal ASIO 2.2 Driver
// AVX2 1-pass stereo int32 interleave kernel (8 frames = 64B cache line per iteration).
// NOTE: This translation unit ONLY is compiled with /arch:AVX2 in CMakeLists.txt.

#include "interleave_simd.h"

#include <immintrin.h>

namespace nuddc::asio {

void InterleavePcmS32_Avx2(int32_t* dstInterleaved,
                           const int32_t* ch0,
                           const int32_t* ch1,
                           uint32_t frameCount) noexcept
{
    if (dstInterleaved == nullptr || frameCount == 0U) {
        return;
    }
    if (ch0 == nullptr || ch1 == nullptr) {
        NuddcInterleavePcmS32NoSimd(dstInterleaved, ch0, ch1, frameCount);
        return;
    }

    size_t i = 0;
    const size_t total = static_cast<size_t>(frameCount);

    // Main AVX2 loop: 8 stereo frames (64 bytes = 1 full cache line) per iteration.
    const size_t avx2End = total & ~static_cast<size_t>(7U);
    for (; i < avx2End; i += 8U) {
        const __m256i l = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ch0 + i));
        const __m256i r = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ch1 + i));

        // lo = [L0, R0, L1, R1 | L4, R4, L5, R5]
        // hi = [L2, R2, L3, R3 | L6, R6, L7, R7]
        const __m256i lo = _mm256_unpacklo_epi32(l, r);
        const __m256i hi = _mm256_unpackhi_epi32(l, r);

        // out0 = [L0, R0, L1, R1, L2, R2, L3, R3] (frames 0..3)
        // out1 = [L4, R4, L5, R5, L6, R6, L7, R7] (frames 4..7)
        const __m256i out0 = _mm256_permute2x128_si256(lo, hi, 0x20);
        const __m256i out1 = _mm256_permute2x128_si256(lo, hi, 0x31);

        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dstInterleaved + i * 2U),      out0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dstInterleaved + i * 2U + 8U), out1);
    }

    // 4-frame SSE/AVX tail
    if (i + 4U <= total) {
        const __m128i l  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch0 + i));
        const __m128i r  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch1 + i));
        const __m128i lo = _mm_unpacklo_epi32(l, r);
        const __m128i hi = _mm_unpackhi_epi32(l, r);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dstInterleaved + i * 2U),      lo);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dstInterleaved + i * 2U + 4U), hi);
        i += 4U;
    }

    // Scalar tail (< 4 frames)
    for (; i < total; ++i) {
        dstInterleaved[i * 2U]      = ch0[i];
        dstInterleaved[i * 2U + 1U] = ch1[i];
    }

    _mm256_zeroupper();
}

} // namespace nuddc::asio
