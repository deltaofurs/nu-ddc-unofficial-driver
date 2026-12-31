// SPDX-License-Identifier: GPL-3.0-only
// WATERFALL NU-DDC Minimal ASIO 2.2 Driver
// CPUID SIMD dispatcher, SSE2 & Scalar interleave kernels, ring wrap writer, v2 DSD packer stubs.
// NOTE: Compiled WITHOUT /arch:AVX2 (baseline SSE2) so non-AVX2 CPUs execute safely.

#include "interleave_simd.h"
#include "nuddc_abi.h"

#include <emmintrin.h> // SSE2 (+ _mm_stream_si128, _mm_sfence via xmmintrin.h)
#include <intrin.h>    // __cpuid, __cpuidex, _xgetbv

#include <atomic>

namespace nuddc::asio {

namespace {

#if defined(_MSC_VER) && !defined(_DEBUG)
#pragma optimize("t", off)
#pragma optimize("s", on)
#endif

// Lock-free atomic SIMD level cache (0=uninit, 1=Scalar, 2=Sse2, 3=Avx2; 0 _Init_thread_*).
std::atomic<uint32_t> g_cachedSimdLevel{0U};

constexpr bool IsPowerOfTwo(uint32_t x) noexcept
{
    return (x != 0U) && ((x & (x - 1U)) == 0U);
}

// True 0-SIMD pure-integer silence fill (rep stosq on x64 / rep stosd on x86).
// Emits ZERO XMM/YMM/ZMM instructions and ZERO CRT memset calls.
__declspec(noinline) void FillSilenceContiguousNoSimd(int32_t* dst,
                                                      uint32_t frames,
                                                      uint32_t silenceWord) noexcept
{
    if (dst == nullptr || frames == 0U) {
        return;
    }
#if defined(_M_X64)
    const unsigned __int64 pair =
        static_cast<unsigned __int64>(silenceWord) |
        (static_cast<unsigned __int64>(silenceWord) << 32);
    __stosq(reinterpret_cast<unsigned __int64*>(dst), pair, static_cast<size_t>(frames));
#elif defined(_M_IX86)
    __stosd(reinterpret_cast<unsigned long*>(dst),
            static_cast<unsigned long>(silenceWord),
            static_cast<size_t>(frames) * 2U);
#else
    const int32_t word = static_cast<int32_t>(silenceWord);
    const size_t totalWords = static_cast<size_t>(frames) * 2U;
    for (size_t i = 0; i < totalWords; ++i) {
        dst[i] = word;
    }
#endif
}

// True 0-SIMD pure-integer non-temporal silence fill core (MOVNTI, no SFENCE).
// Emits ZERO XMM/YMM/ZMM instructions and ZERO CRT memset calls, with safe alignment fallback.
// Returns true iff at least one weakly-ordered MOVNTI store was issued.
__declspec(noinline) bool FillSilenceContiguousNoSimdNtNoFence(int32_t* dst,
                                                               uint32_t frames,
                                                               uint32_t silenceWord) noexcept
{
    if (dst == nullptr || frames == 0U) {
        return false;
    }
    const size_t total = static_cast<size_t>(frames);
#if defined(_M_X64)
    if ((reinterpret_cast<uintptr_t>(dst) & 7U) != 0U) {
        FillSilenceContiguousNoSimd(dst, frames, silenceWord);
        return false;
    }
    auto* dst64 = reinterpret_cast<__int64*>(dst);
    const __int64 pair = static_cast<__int64>(
        static_cast<uint64_t>(silenceWord) |
        (static_cast<uint64_t>(silenceWord) << 32));
#pragma loop(no_vector)
    for (size_t i = 0; i < total; ++i) {
        _mm_stream_si64(dst64 + i, pair);
    }
    return true;
#elif defined(_M_IX86)
    if ((reinterpret_cast<uintptr_t>(dst) & 3U) != 0U) {
        FillSilenceContiguousNoSimd(dst, frames, silenceWord);
        return false;
    }
    auto* dst32 = reinterpret_cast<int*>(dst);
    const int word = static_cast<int>(silenceWord);
#pragma loop(no_vector)
    for (size_t i = 0; i < total; ++i) {
        _mm_stream_si32(dst32 + i * 2U,      word);
        _mm_stream_si32(dst32 + i * 2U + 1U, word);
    }
    return true;
#else
    FillSilenceContiguousNoSimd(dst, frames, silenceWord);
    return false;
#endif
}

// Default SSE2 temporal silence fill (cold /Os; SSE2 is mandatory baseline on Win10 x86/x64;
// explicit 0-SIMD / 0-SIMD-NT modes dispatch to FillSilenceContiguousNoSimd* above).
__declspec(noinline) void FillSilenceContiguous(int32_t* dst,
                                                uint32_t frames,
                                                uint32_t silenceWord) noexcept
{
    if (dst == nullptr || frames == 0U) {
        return;
    }
    const int32_t word = static_cast<int32_t>(silenceWord);
    const size_t totalWords = static_cast<size_t>(frames) * 2U;
    size_t i = 0;

#if defined(_M_X64) || defined(_M_IX86)
    const __m128i fillVec = _mm_set1_epi32(word);
    const size_t end4 = totalWords & ~static_cast<size_t>(3U);
    for (; i < end4; i += 4U) {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), fillVec);
    }
#endif
    for (; i < totalWords; ++i) {
        dst[i] = word;
    }
}

// Non-inlined SSE2 non-temporal silence fill core (cold /Os, MOVNTDQ, no SFENCE).
// Returns true iff at least one weakly-ordered MOVNTDQ store was issued.
__declspec(noinline) bool FillSilenceContiguousSse2NtNoFence(int32_t* dst,
                                                             uint32_t frames,
                                                             uint32_t silenceWord) noexcept
{
    if (dst == nullptr || frames == 0U) {
        return false;
    }

#if defined(_M_X64) || defined(_M_IX86)
    const uintptr_t dstAddr = reinterpret_cast<uintptr_t>(dst);
    if ((dstAddr & 7U) != 0U) {
        FillSilenceContiguous(dst, frames, silenceWord);
        return false;
    }

    const int32_t word  = static_cast<int32_t>(silenceWord);
    const size_t  total = static_cast<size_t>(frames);
    size_t i = 0;
    bool issuedNtStore = false;

    // 1-frame (8B) scalar head when dstAddr % 16 == 8 so subsequent stores are 16B aligned.
    if ((dstAddr & 15U) != 0U) {
        dst[0] = word;
        dst[1] = word;
        i = 1U;
    }

    const __m128i fillVec = _mm_set1_epi32(word);
    const size_t  rem     = total - i;
    const size_t  end2    = i + (rem & ~static_cast<size_t>(1U));
    if (i < end2) {
        issuedNtStore = true;
        for (; i < end2; i += 2U) {
            _mm_stream_si128(reinterpret_cast<__m128i*>(dst + i * 2U), fillVec);
        }
    }
    for (; i < total; ++i) {
        dst[i * 2U]      = word;
        dst[i * 2U + 1U] = word;
    }
    return issuedNtStore;
#else
    FillSilenceContiguous(dst, frames, silenceWord);
    return false;
#endif
}

#if !(defined(NUDDC_ASIO_DLL_BUILD) && defined(_M_X64))
__declspec(noinline) void InterleaveNullSafe_Scalar(int32_t* dst,
                                                    const int32_t* ch0,
                                                    const int32_t* ch1,
                                                    uint32_t frames) noexcept
{
    if (ch0 == nullptr && ch1 == nullptr) {
        FillSilenceContiguousNoSimd(dst, frames, 0U);
        return;
    }
    if (ch0 != nullptr) {
#pragma loop(no_vector)
        for (size_t i = 0; i < frames; ++i) {
            dst[i * 2U]      = ch0[i];
            dst[i * 2U + 1U] = 0;
        }
    } else {
#pragma loop(no_vector)
        for (size_t i = 0; i < frames; ++i) {
            dst[i * 2U]      = 0;
            dst[i * 2U + 1U] = ch1[i];
        }
    }
}
#endif

__declspec(noinline) void InterleaveNullSafe_Sse2(int32_t* dst,
                                                  const int32_t* ch0,
                                                  const int32_t* ch1,
                                                  uint32_t frames) noexcept
{
    if (ch0 == nullptr && ch1 == nullptr) {
        FillSilenceContiguous(dst, frames, 0U);
        return;
    }

    const __m128i zero = _mm_setzero_si128();
    const size_t sseEnd = static_cast<size_t>(frames) & ~static_cast<size_t>(3U);
    size_t i = 0;

    if (ch0 != nullptr) {
        for (; i < sseEnd; i += 4U) {
            const __m128i l  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch0 + i));
            const __m128i lo = _mm_unpacklo_epi32(l, zero);
            const __m128i hi = _mm_unpackhi_epi32(l, zero);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 2U),      lo);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 2U + 4U), hi);
        }
        for (; i < frames; ++i) {
            dst[i * 2U]      = ch0[i];
            dst[i * 2U + 1U] = 0;
        }
    } else {
        for (; i < sseEnd; i += 4U) {
            const __m128i r  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch1 + i));
            const __m128i lo = _mm_unpacklo_epi32(zero, r);
            const __m128i hi = _mm_unpackhi_epi32(zero, r);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 2U),      lo);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 2U + 4U), hi);
        }
        for (; i < frames; ++i) {
            dst[i * 2U]      = 0;
            dst[i * 2U + 1U] = ch1[i];
        }
    }
}

__declspec(noinline) bool InterleaveNullSafe_Sse2NtNoFence(int32_t* dst,
                                                           const int32_t* ch0,
                                                           const int32_t* ch1,
                                                           uint32_t frames) noexcept
{
    if (ch0 == nullptr && ch1 == nullptr) {
        return FillSilenceContiguousSse2NtNoFence(dst, frames, 0U);
    }

#if defined(_M_X64) || defined(_M_IX86)
    const uintptr_t dstAddr = reinterpret_cast<uintptr_t>(dst);
    if ((dstAddr & 7U) != 0U) {
        InterleaveNullSafe_Sse2(dst, ch0, ch1, frames);
        return false;
    }

    const size_t total = static_cast<size_t>(frames);
    size_t i = 0;
    bool issuedNtStore = false;

    if ((dstAddr & 15U) != 0U) {
        dst[0] = (ch0 != nullptr) ? ch0[0] : 0;
        dst[1] = (ch1 != nullptr) ? ch1[0] : 0;
        i = 1U;
    }

    const __m128i zero   = _mm_setzero_si128();
    const size_t  rem    = total - i;
    const size_t  sseEnd = i + (rem & ~static_cast<size_t>(3U));

    if (ch0 != nullptr) {
        for (; i < sseEnd; i += 4U) {
            const __m128i l  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch0 + i));
            const __m128i lo = _mm_unpacklo_epi32(l, zero);
            const __m128i hi = _mm_unpackhi_epi32(l, zero);
            int32_t* p = dst + i * 2U;
            _mm_stream_si128(reinterpret_cast<__m128i*>(p),      lo);
            _mm_stream_si128(reinterpret_cast<__m128i*>(p + 4U), hi);
            issuedNtStore = true;
        }
        for (; i < total; ++i) {
            dst[i * 2U]      = ch0[i];
            dst[i * 2U + 1U] = 0;
        }
    } else {
        for (; i < sseEnd; i += 4U) {
            const __m128i r  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch1 + i));
            const __m128i lo = _mm_unpacklo_epi32(zero, r);
            const __m128i hi = _mm_unpackhi_epi32(zero, r);
            int32_t* p = dst + i * 2U;
            _mm_stream_si128(reinterpret_cast<__m128i*>(p),      lo);
            _mm_stream_si128(reinterpret_cast<__m128i*>(p + 4U), hi);
            issuedNtStore = true;
        }
        for (; i < total; ++i) {
            dst[i * 2U]      = 0;
            dst[i * 2U + 1U] = ch1[i];
        }
    }

    return issuedNtStore;
#else
    InterleaveNullSafe_Sse2(dst, ch0, ch1, frames);
    return false;
#endif
}

// Cold mono-channel pure-integer GPR fallback (/Os, noinline keeps hot stereo loop tight).
__declspec(noinline) void InterleaveMono_NoSimd(int32_t* dstInterleaved,
                                                const int32_t* ch0,
                                                const int32_t* ch1,
                                                size_t total) noexcept
{
#if defined(_M_X64)
    auto* dst64 = reinterpret_cast<volatile uint64_t*>(dstInterleaved);
    if (ch0 != nullptr) {
        const auto* l = reinterpret_cast<const uint32_t*>(ch0);
#pragma loop(no_vector)
        for (size_t i = 0; i < total; ++i) {
            dst64[i] = static_cast<uint64_t>(l[i]);
        }
    } else {
        const auto* r = reinterpret_cast<const uint32_t*>(ch1);
#pragma loop(no_vector)
        for (size_t i = 0; i < total; ++i) {
            dst64[i] = static_cast<uint64_t>(r[i]) << 32;
        }
    }
#else
    auto* dst32 = reinterpret_cast<volatile int32_t*>(dstInterleaved);
    if (ch0 != nullptr) {
#pragma loop(no_vector)
        for (size_t i = 0; i < total; ++i) {
            dst32[i * 2U]      = ch0[i];
            dst32[i * 2U + 1U] = 0;
        }
    } else {
#pragma loop(no_vector)
        for (size_t i = 0; i < total; ++i) {
            dst32[i * 2U]      = 0;
            dst32[i * 2U + 1U] = ch1[i];
        }
    }
#endif
}

// Cold mono-channel pure-integer MOVNTI fallback (/Os, noinline keeps hot stereo loop tight).
__declspec(noinline) void InterleaveMono_NoSimdNtNoFence(int32_t* dstInterleaved,
                                                         const int32_t* ch0,
                                                         const int32_t* ch1,
                                                         size_t total) noexcept
{
#if defined(_M_X64)
    auto* dst64 = reinterpret_cast<__int64*>(dstInterleaved);
    if (ch0 != nullptr) {
        const auto* l = reinterpret_cast<const uint32_t*>(ch0);
#pragma loop(no_vector)
        for (size_t i = 0; i < total; ++i) {
            _mm_stream_si64(dst64 + i, static_cast<__int64>(static_cast<uint64_t>(l[i])));
        }
    } else {
        const auto* r = reinterpret_cast<const uint32_t*>(ch1);
#pragma loop(no_vector)
        for (size_t i = 0; i < total; ++i) {
            _mm_stream_si64(dst64 + i, static_cast<__int64>(static_cast<uint64_t>(r[i]) << 32));
        }
    }
#elif defined(_M_IX86)
    auto* dst32 = reinterpret_cast<int*>(dstInterleaved);
    if (ch0 != nullptr) {
#pragma loop(no_vector)
        for (size_t i = 0; i < total; ++i) {
            _mm_stream_si32(dst32 + i * 2U,      static_cast<int>(ch0[i]));
            _mm_stream_si32(dst32 + i * 2U + 1U, 0);
        }
    } else {
#pragma loop(no_vector)
        for (size_t i = 0; i < total; ++i) {
            _mm_stream_si32(dst32 + i * 2U,      0);
            _mm_stream_si32(dst32 + i * 2U + 1U, static_cast<int>(ch1[i]));
        }
    }
#else
    (void)dstInterleaved;
    (void)ch0;
    (void)ch1;
    (void)total;
#endif
}

#if defined(_MSC_VER) && !defined(_DEBUG)
#pragma optimize("s", off)
#pragma optimize("t", on)
#endif

// Non-inlined SSE2 non-temporal stereo interleave core (MOVNTDQ, unfenced).
// Returns true iff at least one weakly-ordered MOVNTDQ store was issued.
#if defined(_MSC_VER)
#pragma code_seg(".text$01hot")
#endif
__declspec(noinline) bool InterleavePcmS32Sse2NtUnfenced(int32_t* dstInterleaved,
                                                         const int32_t* ch0,
                                                         const int32_t* ch1,
                                                         uint32_t frameCount) noexcept
{
    if (dstInterleaved == nullptr || frameCount == 0U) {
        return false;
    }
    if (ch0 == nullptr || ch1 == nullptr) {
        return InterleaveNullSafe_Sse2NtNoFence(dstInterleaved, ch0, ch1, frameCount);
    }

    // MOVNTDQ (_mm_stream_si128) strictly requires 16-byte destination alignment.
    // Because each stereo frame is 8 bytes, any destination not 8-byte aligned cannot be
    // aligned to 16 bytes by a frame head; fall back cleanly to unaligned temporal SSE2.
    const uintptr_t dstAddr = reinterpret_cast<uintptr_t>(dstInterleaved);
    if ((dstAddr & 7U) != 0U) {
        InterleavePcmS32_Sse2(dstInterleaved, ch0, ch1, frameCount);
        return false;
    }

    const size_t total = static_cast<size_t>(frameCount);
    size_t i = 0;
    bool issuedNtStore = false;

    // 1-frame scalar head when dstAddr % 16 == 8 so all subsequent SIMD stores are 16B aligned.
    if ((dstAddr & 15U) != 0U) {
        dstInterleaved[0] = ch0[0];
        dstInterleaved[1] = ch1[0];
        i = 1U;
    }

    // 2x unrolled SSE2 non-temporal loop: 8 stereo frames (64B = 1 full cache line) per iter.
    const size_t rem  = total - i;
    const size_t end8 = i + (rem & ~static_cast<size_t>(7U));
    if (i < end8) {
        issuedNtStore = true;
        for (; i < end8; i += 8U) {
            const __m128i l0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch0 + i));
            const __m128i r0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch1 + i));
            const __m128i l1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch0 + i + 4U));
            const __m128i r1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch1 + i + 4U));

            const __m128i lo0 = _mm_unpacklo_epi32(l0, r0); // [L0, R0, L1, R1]
            const __m128i hi0 = _mm_unpackhi_epi32(l0, r0); // [L2, R2, L3, R3]
            const __m128i lo1 = _mm_unpacklo_epi32(l1, r1); // [L4, R4, L5, R5]
            const __m128i hi1 = _mm_unpackhi_epi32(l1, r1); // [L6, R6, L7, R7]

            int32_t* dst = dstInterleaved + i * 2U;
            _mm_stream_si128(reinterpret_cast<__m128i*>(dst),       lo0);
            _mm_stream_si128(reinterpret_cast<__m128i*>(dst + 4U),  hi0);
            _mm_stream_si128(reinterpret_cast<__m128i*>(dst + 8U),  lo1);
            _mm_stream_si128(reinterpret_cast<__m128i*>(dst + 12U), hi1);
        }
    }

    // 4-frame (32-byte) 16B-aligned SSE2 non-temporal tail
    if (i + 4U <= total) {
        const __m128i l  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch0 + i));
        const __m128i r  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch1 + i));
        const __m128i lo = _mm_unpacklo_epi32(l, r);
        const __m128i hi = _mm_unpackhi_epi32(l, r);
        int32_t* dst = dstInterleaved + i * 2U;
        _mm_stream_si128(reinterpret_cast<__m128i*>(dst),      lo);
        _mm_stream_si128(reinterpret_cast<__m128i*>(dst + 4U), hi);
        i += 4U;
        issuedNtStore = true;
    }

    // Scalar tail (< 4 frames)
    for (; i < total; ++i) {
        dstInterleaved[i * 2U]      = ch0[i];
        dstInterleaved[i * 2U + 1U] = ch1[i];
    }

    return issuedNtStore;
}
#if defined(_MSC_VER)
#pragma code_seg()
#endif

// Non-inlined true 0-SIMD pure-integer GPR non-temporal stereo interleave core (MOVNTI, unfenced).
// Emits ZERO XMM/YMM/ZMM instructions and ZERO CRT memcpy/memset calls.
// Returns true iff at least one weakly-ordered MOVNTI store was issued.
#if defined(_MSC_VER)
#pragma code_seg(".text$02warm")
#endif
__declspec(noinline) bool InterleavePcmS32NoSimdNtUnfenced(int32_t* dstInterleaved,
                                                           const int32_t* ch0,
                                                           const int32_t* ch1,
                                                           uint32_t frameCount) noexcept
{
    if (dstInterleaved == nullptr || frameCount == 0U) {
        return false;
    }
    if (ch0 == nullptr && ch1 == nullptr) {
        return FillSilenceContiguousNoSimdNtNoFence(dstInterleaved, frameCount, 0U);
    }

    const size_t total = static_cast<size_t>(frameCount);
#if defined(_M_X64)
    // Require 8-byte alignment for 64-bit MOVNTI; fall back safely to pure-integer temporal GPR.
    if ((reinterpret_cast<uintptr_t>(dstInterleaved) & 7U) != 0U) {
        NuddcInterleavePcmS32NoSimd(dstInterleaved, ch0, ch1, frameCount);
        return false;
    }
    auto* dst64 = reinterpret_cast<__int64*>(dstInterleaved);
    if (ch0 != nullptr && ch1 != nullptr) {
        const auto* l = reinterpret_cast<const uint32_t*>(ch0);
        const auto* r = reinterpret_cast<const uint32_t*>(ch1);
        size_t i = 0U;
        const size_t end4 = total & ~static_cast<size_t>(3U);
#pragma loop(no_vector)
        for (; i < end4; i += 4U) {
            const __int64 p0 = static_cast<__int64>(
                static_cast<uint64_t>(l[i])      | (static_cast<uint64_t>(r[i])      << 32));
            const __int64 p1 = static_cast<__int64>(
                static_cast<uint64_t>(l[i + 1U]) | (static_cast<uint64_t>(r[i + 1U]) << 32));
            const __int64 p2 = static_cast<__int64>(
                static_cast<uint64_t>(l[i + 2U]) | (static_cast<uint64_t>(r[i + 2U]) << 32));
            const __int64 p3 = static_cast<__int64>(
                static_cast<uint64_t>(l[i + 3U]) | (static_cast<uint64_t>(r[i + 3U]) << 32));
            _mm_stream_si64(dst64 + i,      p0);
            _mm_stream_si64(dst64 + i + 1U, p1);
            _mm_stream_si64(dst64 + i + 2U, p2);
            _mm_stream_si64(dst64 + i + 3U, p3);
        }
#pragma loop(no_vector)
        for (; i < total; ++i) {
            const __int64 packed = static_cast<__int64>(
                static_cast<uint64_t>(l[i]) |
                (static_cast<uint64_t>(r[i]) << 32));
            _mm_stream_si64(dst64 + i, packed);
        }
    } else {
        InterleaveMono_NoSimdNtNoFence(dstInterleaved, ch0, ch1, total);
    }
    return true;
#elif defined(_M_IX86)
    // Require 4-byte alignment for 32-bit MOVNTI x2; fall back safely to pure-integer temporal GPR.
    if ((reinterpret_cast<uintptr_t>(dstInterleaved) & 3U) != 0U) {
        NuddcInterleavePcmS32NoSimd(dstInterleaved, ch0, ch1, frameCount);
        return false;
    }
    auto* dst32 = reinterpret_cast<int*>(dstInterleaved);
    if (ch0 != nullptr && ch1 != nullptr) {
        size_t i = 0U;
        const size_t end4 = total & ~static_cast<size_t>(3U);
#pragma loop(no_vector)
        for (; i < end4; i += 4U) {
            int* d = dst32 + i * 2U;
            _mm_stream_si32(d,      static_cast<int>(ch0[i]));
            _mm_stream_si32(d + 1U, static_cast<int>(ch1[i]));
            _mm_stream_si32(d + 2U, static_cast<int>(ch0[i + 1U]));
            _mm_stream_si32(d + 3U, static_cast<int>(ch1[i + 1U]));
            _mm_stream_si32(d + 4U, static_cast<int>(ch0[i + 2U]));
            _mm_stream_si32(d + 5U, static_cast<int>(ch1[i + 2U]));
            _mm_stream_si32(d + 6U, static_cast<int>(ch0[i + 3U]));
            _mm_stream_si32(d + 7U, static_cast<int>(ch1[i + 3U]));
        }
#pragma loop(no_vector)
        for (; i < total; ++i) {
            _mm_stream_si32(dst32 + i * 2U,      static_cast<int>(ch0[i]));
            _mm_stream_si32(dst32 + i * 2U + 1U, static_cast<int>(ch1[i]));
        }
    } else {
        InterleaveMono_NoSimdNtNoFence(dstInterleaved, ch0, ch1, total);
    }
    return true;
#else
    NuddcInterleavePcmS32NoSimd(dstInterleaved, ch0, ch1, frameCount);
    return false;
#endif
}

// Single consolidated warm wrap-around ring split helper placed in .text$02warm
// right after InterleavePcmS32NoSimdNtUnfenced (Page 0, 0 XMM, single outer SFENCE).
__declspec(noinline) void WriteInterleavedToRingWrappedWarm(StereoInterleaveFn fn,
                                                            int32_t* ringBase,
                                                            int32_t* seg1Dst,
                                                            uint32_t firstPart,
                                                            const int32_t* ch0,
                                                            const int32_t* ch1,
                                                            uint32_t frameCount) noexcept
{
    const uint32_t secondPart = frameCount - firstPart;
    const int32_t* ch0Rest    = (ch0 != nullptr) ? (ch0 + firstPart) : nullptr;
    const int32_t* ch1Rest    = (ch1 != nullptr) ? (ch1 + firstPart) : nullptr;

#if defined(_M_X64) || defined(_M_IX86)
    using NtUnfencedFn = bool (*)(int32_t*, const int32_t*, const int32_t*, uint32_t) noexcept;
    NtUnfencedFn ntFn = nullptr;
    if (fn == &NuddcInterleavePcmS32Sse2Nt) {
        ntFn = &InterleavePcmS32Sse2NtUnfenced;
    } else if (fn == &NuddcInterleavePcmS32NoSimdNt) {
        ntFn = &InterleavePcmS32NoSimdNtUnfenced;
    }
    if (ntFn != nullptr) {
        const bool issued1 = ntFn(seg1Dst, ch0, ch1, firstPart);
        const bool issued2 = ntFn(ringBase, ch0Rest, ch1Rest, secondPart);
        if (issued1 || issued2) {
            _mm_sfence();
        }
        return;
    }
#endif

    fn(seg1Dst, ch0, ch1, firstPart);
    fn(ringBase, ch0Rest, ch1Rest, secondPart);
}
#if defined(_MSC_VER)
#pragma code_seg()
#endif

} // namespace

#if defined(_MSC_VER) && !defined(_DEBUG)
#pragma optimize("t", off)
#pragma optimize("s", on)
#endif

SimdLevel DetectSimdLevel() noexcept
{
    int cpuInfo[4] = {0, 0, 0, 0};
    __cpuid(cpuInfo, 0);
    const int maxLeaf = cpuInfo[0];
#if defined(NUDDC_ASIO_DLL_BUILD) && defined(_M_X64)
    // x86-64 architectural baseline guarantees SSE2; only probe AVX2 when leaf >= 7.
    if (maxLeaf >= 7) {
        int leaf1[4] = {0, 0, 0, 0};
        __cpuid(leaf1, 1);

        const bool hasOsxsave = (static_cast<uint32_t>(leaf1[2]) & (1U << 27)) != 0U;
        const bool hasAvx     = (static_cast<uint32_t>(leaf1[2]) & (1U << 28)) != 0U;

        if (hasOsxsave && hasAvx) {
            // Verify OS has enabled XMM (bit 1) and YMM (bit 2) state saving via XCR0.
            const unsigned __int64 xcr0 = _xgetbv(0);
            if ((xcr0 & 0x6ULL) == 0x6ULL) {
                int leaf7[4] = {0, 0, 0, 0};
                __cpuidex(leaf7, 7, 0);
                const bool hasAvx2 = (static_cast<uint32_t>(leaf7[1]) & (1U << 5)) != 0U;
                if (hasAvx2) {
                    return SimdLevel::Avx2;
                }
            }
        }
    }

    return SimdLevel::Sse2;
#else
    if (maxLeaf < 1) {
        return SimdLevel::Scalar;
    }

    int leaf1[4] = {0, 0, 0, 0};
    __cpuid(leaf1, 1);

    const bool hasSse2    = (static_cast<uint32_t>(leaf1[3]) & (1U << 26)) != 0U;
    const bool hasOsxsave = (static_cast<uint32_t>(leaf1[2]) & (1U << 27)) != 0U;
    const bool hasAvx     = (static_cast<uint32_t>(leaf1[2]) & (1U << 28)) != 0U;

    if (!hasSse2) {
        return SimdLevel::Scalar;
    }

    if (hasOsxsave && hasAvx && maxLeaf >= 7) {
        // Verify OS has enabled XMM (bit 1) and YMM (bit 2) state saving via XCR0.
        const unsigned __int64 xcr0 = _xgetbv(0);
        if ((xcr0 & 0x6ULL) == 0x6ULL) {
            int leaf7[4] = {0, 0, 0, 0};
            __cpuidex(leaf7, 7, 0);
            const bool hasAvx2 = (static_cast<uint32_t>(leaf7[1]) & (1U << 5)) != 0U;
            if (hasAvx2) {
                return SimdLevel::Avx2;
            }
        }
    }

    return SimdLevel::Sse2;
#endif
}

SimdLevel GetMaxSupportedSimdLevel() noexcept
{
    uint32_t cached = g_cachedSimdLevel.load(std::memory_order_acquire);
    if (cached == 0U) {
        cached = static_cast<uint32_t>(DetectSimdLevel()) + 1U;
        g_cachedSimdLevel.store(cached, std::memory_order_release);
    }
    return static_cast<SimdLevel>(cached - 1U);
}

StereoInterleaveFn SelectPcmS32Interleaver(SimdLevel level) noexcept
{
    switch (level) {
    case SimdLevel::Avx2:
        return &InterleavePcmS32_Avx2;
    case SimdLevel::Sse2:
#if defined(NUDDC_ASIO_DLL_BUILD) && defined(_M_X64)
    case SimdLevel::Scalar:
    default:
        return &InterleavePcmS32_Sse2;
#else
        return &InterleavePcmS32_Sse2;
    case SimdLevel::Scalar:
    default:
        return &InterleavePcmS32_Scalar;
#endif
    }
}

__declspec(noinline) StereoInterleaveFn ResolvePcmS32InterleaverForMode(uint32_t requestedSimdMode) noexcept
{
    if (requestedSimdMode == NUDDC_SIMD_NOSIMD) {
        return &NuddcInterleavePcmS32NoSimd;
    }
#if defined(NUDDC_ASIO_DLL_BUILD) && defined(_M_X64)
    // x86-64 architectural baseline guarantees SSE2/MOVNTDQ/MOVNTI.
    if (requestedSimdMode == NUDDC_SIMD_NOSIMD_NT) {
        return &NuddcInterleavePcmS32NoSimdNt;
    }
    if (requestedSimdMode == NUDDC_SIMD_AVX2) {
        return SelectPcmS32Interleaver(GetMaxSupportedSimdLevel());
    }
    if (requestedSimdMode == NUDDC_SIMD_SSE2_NT) {
        return &NuddcInterleavePcmS32Sse2Nt;
    }
    return &InterleavePcmS32_Sse2;
#else
    const SimdLevel maxLevel = GetMaxSupportedSimdLevel();
    if (requestedSimdMode == NUDDC_SIMD_NOSIMD_NT) {
        return (maxLevel == SimdLevel::Scalar)
            ? &NuddcInterleavePcmS32NoSimd
            : &NuddcInterleavePcmS32NoSimdNt;
    }
    if (requestedSimdMode == NUDDC_SIMD_AVX2) {
        return SelectPcmS32Interleaver(maxLevel);
    }
    if (requestedSimdMode == NUDDC_SIMD_SSE2_NT) {
        return (maxLevel == SimdLevel::Scalar)
            ? &NuddcInterleavePcmS32NoSimd
            : &NuddcInterleavePcmS32Sse2Nt;
    }
    // Mode 0 (NUDDC_SIMD_SSE2): 128-bit SSE2 temporal store (avoids 256-bit AVX2
    // lane wake and keeps the 512 KB ASIO ring on-die in L2/L3). SSE2 is mandatory baseline
    // on Win10 x86/x64; InterleavePcmS32_Scalar serves as the portable pre-SSE2 fallback
    // (explicit 0-SIMD / 0-SIMD-NT modes dispatch above to NuddcInterleavePcmS32NoSimd*).
    const SimdLevel clamped = (maxLevel == SimdLevel::Scalar)
        ? SimdLevel::Scalar
        : SimdLevel::Sse2;
    return SelectPcmS32Interleaver(clamped);
#endif
}

#if !(defined(NUDDC_ASIO_DLL_BUILD) && defined(_M_X64))
// Portable scalar reference / pre-SSE2 fallback (cold /Os; SSE2 is baseline on Win10 x86/x64;
// callers requesting strict zero-XMM codegen use NuddcInterleavePcmS32NoSimd*).
void InterleavePcmS32_Scalar(int32_t* dstInterleaved,
                             const int32_t* ch0,
                             const int32_t* ch1,
                             uint32_t frameCount) noexcept
{
    if (dstInterleaved == nullptr || frameCount == 0U) {
        return;
    }
    if (ch0 == nullptr || ch1 == nullptr) {
        InterleaveNullSafe_Scalar(dstInterleaved, ch0, ch1, frameCount);
        return;
    }

    const size_t total = static_cast<size_t>(frameCount);
#pragma loop(no_vector)
    for (size_t i = 0; i < total; ++i) {
        dstInterleaved[i * 2U]      = ch0[i];
        dstInterleaved[i * 2U + 1U] = ch1[i];
    }
}
#endif

// Cold public NT wrappers (called by start() preroll and unit tests; hot ring commits
// dispatch directly to InterleavePcmS32*Unfenced inside WriteInterleavedToRingUnchecked).
__declspec(noinline) void NuddcInterleavePcmS32Sse2Nt(int32_t* dstInterleaved,
                                                      const int32_t* ch0,
                                                      const int32_t* ch1,
                                                      uint32_t frameCount) noexcept
{
#if defined(_M_X64) || defined(_M_IX86)
    if (InterleavePcmS32Sse2NtUnfenced(dstInterleaved, ch0, ch1, frameCount)) {
        _mm_sfence();
    }
#else
    InterleavePcmS32_Sse2(dstInterleaved, ch0, ch1, frameCount);
#endif
}

__declspec(noinline) void NuddcInterleavePcmS32NoSimdNt(int32_t* dstInterleaved,
                                                        const int32_t* ch0,
                                                        const int32_t* ch1,
                                                        uint32_t frameCount) noexcept
{
#if defined(_M_X64) || defined(_M_IX86)
    if (InterleavePcmS32NoSimdNtUnfenced(dstInterleaved, ch0, ch1, frameCount)) {
        _mm_sfence();
    }
#else
    NuddcInterleavePcmS32NoSimd(dstInterleaved, ch0, ch1, frameCount);
#endif
}

#if defined(_MSC_VER) && !defined(_DEBUG)
#pragma optimize("s", off)
#pragma optimize("t", on)
#endif

#if defined(_MSC_VER)
#pragma code_seg(".text$02warm")
#endif
void InterleavePcmS32_Sse2(int32_t* dstInterleaved,
                           const int32_t* ch0,
                           const int32_t* ch1,
                           uint32_t frameCount) noexcept
{
    if (dstInterleaved == nullptr || frameCount == 0U) {
        return;
    }
    if (ch0 == nullptr || ch1 == nullptr) {
        InterleaveNullSafe_Sse2(dstInterleaved, ch0, ch1, frameCount);
        return;
    }

    const size_t total = static_cast<size_t>(frameCount);
    size_t i = 0;

    // 2x unrolled SSE2 loop: 8 stereo frames (64 bytes = 1 full cache line) per iteration.
    const size_t end8 = total & ~static_cast<size_t>(7U);
    for (; i < end8; i += 8U) {
        const __m128i l0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch0 + i));
        const __m128i r0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch1 + i));
        const __m128i l1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch0 + i + 4U));
        const __m128i r1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch1 + i + 4U));

        const __m128i lo0 = _mm_unpacklo_epi32(l0, r0); // [L0, R0, L1, R1]
        const __m128i hi0 = _mm_unpackhi_epi32(l0, r0); // [L2, R2, L3, R3]
        const __m128i lo1 = _mm_unpacklo_epi32(l1, r1); // [L4, R4, L5, R5]
        const __m128i hi1 = _mm_unpackhi_epi32(l1, r1); // [L6, R6, L7, R7]

        int32_t* dst = dstInterleaved + i * 2U;
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst),       lo0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 4U),  hi0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 8U),  lo1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 12U), hi1);
    }

    // 4-frame SSE2 tail
    if (i + 4U <= total) {
        const __m128i l  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch0 + i));
        const __m128i r  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ch1 + i));
        const __m128i lo = _mm_unpacklo_epi32(l, r);
        const __m128i hi = _mm_unpackhi_epi32(l, r);
        int32_t* dst = dstInterleaved + i * 2U;
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst),      lo);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 4U), hi);
        i += 4U;
    }

    // Scalar tail (< 4 frames)
    for (; i < total; ++i) {
        dstInterleaved[i * 2U]      = ch0[i];
        dstInterleaved[i * 2U + 1U] = ch1[i];
    }
}

__declspec(noinline) void NuddcInterleavePcmS32NoSimd(int32_t* dstInterleaved,
                                                      const int32_t* ch0,
                                                      const int32_t* ch1,
                                                      uint32_t frameCount) noexcept
{
    if (dstInterleaved == nullptr || frameCount == 0U) {
        return;
    }
    if (ch0 == nullptr && ch1 == nullptr) {
        FillSilenceContiguousNoSimd(dstInterleaved, frameCount, 0U);
        return;
    }

    const size_t total = static_cast<size_t>(frameCount);
#if defined(_M_X64)
    // Pack each stereo {L, R} pair into a single 64-bit GPR store on x64 with volatile
    // destination + loop(no_vector) so MSVC NEVER emits XMM/YMM/ZMM or CRT memcpy/memset.
    auto* dst64 = reinterpret_cast<volatile uint64_t*>(dstInterleaved);
    if (ch0 != nullptr && ch1 != nullptr) {
        const auto* l = reinterpret_cast<const uint32_t*>(ch0);
        const auto* r = reinterpret_cast<const uint32_t*>(ch1);
        size_t i = 0U;
        const size_t end4 = total & ~static_cast<size_t>(3U);
#pragma loop(no_vector)
        for (; i < end4; i += 4U) {
            const uint64_t p0 = static_cast<uint64_t>(l[i])      | (static_cast<uint64_t>(r[i])      << 32);
            const uint64_t p1 = static_cast<uint64_t>(l[i + 1U]) | (static_cast<uint64_t>(r[i + 1U]) << 32);
            const uint64_t p2 = static_cast<uint64_t>(l[i + 2U]) | (static_cast<uint64_t>(r[i + 2U]) << 32);
            const uint64_t p3 = static_cast<uint64_t>(l[i + 3U]) | (static_cast<uint64_t>(r[i + 3U]) << 32);
            dst64[i]      = p0;
            dst64[i + 1U] = p1;
            dst64[i + 2U] = p2;
            dst64[i + 3U] = p3;
        }
#pragma loop(no_vector)
        for (; i < total; ++i) {
            const uint64_t packed =
                static_cast<uint64_t>(l[i]) |
                (static_cast<uint64_t>(r[i]) << 32);
            dst64[i] = packed;
        }
    } else {
        InterleaveMono_NoSimd(dstInterleaved, ch0, ch1, total);
    }
#else
    auto* dst32 = reinterpret_cast<volatile int32_t*>(dstInterleaved);
    if (ch0 != nullptr && ch1 != nullptr) {
        size_t i = 0U;
        const size_t end4 = total & ~static_cast<size_t>(3U);
#pragma loop(no_vector)
        for (; i < end4; i += 4U) {
            volatile int32_t* d = dst32 + i * 2U;
            d[0] = ch0[i];
            d[1] = ch1[i];
            d[2] = ch0[i + 1U];
            d[3] = ch1[i + 1U];
            d[4] = ch0[i + 2U];
            d[5] = ch1[i + 2U];
            d[6] = ch0[i + 3U];
            d[7] = ch1[i + 3U];
        }
#pragma loop(no_vector)
        for (; i < total; ++i) {
            dst32[i * 2U]      = ch0[i];
            dst32[i * 2U + 1U] = ch1[i];
        }
    } else {
        InterleaveMono_NoSimd(dstInterleaved, ch0, ch1, total);
    }
#endif
}
#if defined(_MSC_VER)
#pragma code_seg()
#endif

#if defined(_MSC_VER)
#pragma code_seg(".text$01hot")
#endif
__declspec(noinline) void WriteInterleavedToRingUnchecked(StereoInterleaveFn fn,
                                                          int32_t* ringBase,
                                                          uint32_t ringCapacityFrames,
                                                          uint64_t writeFrameIndex,
                                                          const int32_t* ch0,
                                                          const int32_t* ch1,
                                                          uint32_t frameCount) noexcept
{
    const uint32_t mask      = ringCapacityFrames - 1U;
    const uint32_t startIdx  = static_cast<uint32_t>(writeFrameIndex & static_cast<uint64_t>(mask));
    const uint32_t firstPart = ringCapacityFrames - startIdx;
    int32_t* const seg1Dst   = ringBase + static_cast<size_t>(startIdx) * 2U;

    if (firstPart < frameCount) {
        WriteInterleavedToRingWrappedWarm(fn, ringBase, seg1Dst, firstPart, ch0, ch1, frameCount);
        return;
    }

#if defined(_M_X64) || defined(_M_IX86)
    bool issuedNt = false;
    if (fn == &NuddcInterleavePcmS32Sse2Nt) {
        issuedNt = InterleavePcmS32Sse2NtUnfenced(seg1Dst, ch0, ch1, frameCount);
    } else if (fn == &NuddcInterleavePcmS32NoSimdNt) {
        issuedNt = InterleavePcmS32NoSimdNtUnfenced(seg1Dst, ch0, ch1, frameCount);
    } else {
        fn(seg1Dst, ch0, ch1, frameCount);
        return;
    }
    if (issuedNt) {
        _mm_sfence();
    }
#else
    fn(seg1Dst, ch0, ch1, frameCount);
#endif
}
#if defined(_MSC_VER)
#pragma code_seg()
#if !defined(_DEBUG)
#pragma optimize("t", off)
#pragma optimize("s", on)
#endif
#endif

// Checked public ring writer (cold /Os, stripped by /OPT:REF in DLL, retains full
// parameter validation for unit tests).
void WriteInterleavedToRing(StereoInterleaveFn fn,
                            int32_t* ringBase,
                            uint32_t ringCapacityFrames,
                            uint64_t writeFrameIndex,
                            const int32_t* ch0,
                            const int32_t* ch1,
                            uint32_t frameCount) noexcept
{
    if (fn == nullptr ||
        ringBase == nullptr ||
        !IsPowerOfTwo(ringCapacityFrames) ||
        frameCount == 0U ||
        frameCount > ringCapacityFrames) {
        return;
    }
    WriteInterleavedToRingUnchecked(fn,
                                    ringBase,
                                    ringCapacityFrames,
                                    writeFrameIndex,
                                    ch0,
                                    ch1,
                                    frameCount);
}

__declspec(noinline) void WriteSilenceToRingForMode(int32_t* ringBase,
                                                    uint32_t ringCapacityFrames,
                                                    uint64_t writeFrameIndex,
                                                    uint32_t frameCount,
                                                    uint32_t silenceWord,
                                                    uint32_t simdMode) noexcept
{
    if (ringBase == nullptr || !IsPowerOfTwo(ringCapacityFrames) || frameCount == 0U) {
        return;
    }

    int32_t* segDsts[2]   = { ringBase, ringBase };
    uint32_t segFrames[2] = { ringCapacityFrames, 0U };
    if (frameCount < ringCapacityFrames) {
        const uint32_t startIdx  = static_cast<uint32_t>(writeFrameIndex & static_cast<uint64_t>(ringCapacityFrames - 1U));
        const uint32_t firstPart = ringCapacityFrames - startIdx;
        segDsts[0] = ringBase + static_cast<size_t>(startIdx) * 2U;
        if (firstPart >= frameCount) {
            segFrames[0] = frameCount;
        } else {
            segFrames[0] = firstPart;
            segFrames[1] = frameCount - firstPart;
        }
    }

#if !(defined(NUDDC_ASIO_DLL_BUILD) && defined(_M_X64))
    const bool hasSse2 = (GetMaxSupportedSimdLevel() != SimdLevel::Scalar);
#endif

#if defined(_M_X64) || defined(_M_IX86)
    using NtFillNoFenceFn = bool (*)(int32_t*, uint32_t, uint32_t) noexcept;
    NtFillNoFenceFn ntFillFn = nullptr;
#if !(defined(NUDDC_ASIO_DLL_BUILD) && defined(_M_X64))
    if (hasSse2)
#endif
    {
        if (simdMode == NUDDC_SIMD_NOSIMD_NT) {
            ntFillFn = &FillSilenceContiguousNoSimdNtNoFence;
        } else if (simdMode == NUDDC_SIMD_SSE2_NT) {
            ntFillFn = &FillSilenceContiguousSse2NtNoFence;
        }
    }
    if (ntFillFn != nullptr) {
        bool issuedNt = false;
        for (int seg = 0; seg < 2; ++seg) {
            if (segFrames[seg] > 0U && ntFillFn(segDsts[seg], segFrames[seg], silenceWord)) {
                issuedNt = true;
            }
        }
        if (issuedNt) {
            _mm_sfence();
        }
        return;
    }
#endif

    // Default fill uses SSE2 temporal stores (SSE2 is baseline on Win10 x86/x64);
    // explicit 0-SIMD / 0-SIMD-NT modes and pre-SSE2 Scalar fallback dispatch to pure-integer helpers.
    using FillFn = void (*)(int32_t*, uint32_t, uint32_t) noexcept;
#if defined(NUDDC_ASIO_DLL_BUILD) && defined(_M_X64)
    const FillFn fillFn = (simdMode == NUDDC_SIMD_NOSIMD)
        ? &FillSilenceContiguousNoSimd
        : &FillSilenceContiguous;
#else
    const FillFn fillFn = (!hasSse2 ||
                           simdMode == NUDDC_SIMD_NOSIMD ||
                           simdMode == NUDDC_SIMD_NOSIMD_NT)
        ? &FillSilenceContiguousNoSimd
        : &FillSilenceContiguous;
#endif

    for (int seg = 0; seg < 2; ++seg) {
        if (segFrames[seg] > 0U) {
            fillFn(segDsts[seg], segFrames[seg], silenceWord);
        }
    }
}

void PackDsdU32Be_Scalar(uint32_t* dstInterleaved,
                         const uint8_t* ch0Bytes,
                         const uint8_t* ch1Bytes,
                         uint32_t word32Frames) noexcept
{
    if (dstInterleaved == nullptr || word32Frames == 0U) {
        return;
    }

    constexpr uint32_t kDsdSilence = 0x69696969U;
    for (uint32_t i = 0; i < word32Frames; ++i) {
        const size_t off = static_cast<size_t>(i) * 4U;
        const uint32_t w0 = (ch0Bytes != nullptr)
            ? ((static_cast<uint32_t>(ch0Bytes[off + 0U]) << 24) |
               (static_cast<uint32_t>(ch0Bytes[off + 1U]) << 16) |
               (static_cast<uint32_t>(ch0Bytes[off + 2U]) << 8)  |
               (static_cast<uint32_t>(ch0Bytes[off + 3U])))
            : kDsdSilence;
        const uint32_t w1 = (ch1Bytes != nullptr)
            ? ((static_cast<uint32_t>(ch1Bytes[off + 0U]) << 24) |
               (static_cast<uint32_t>(ch1Bytes[off + 1U]) << 16) |
               (static_cast<uint32_t>(ch1Bytes[off + 2U]) << 8)  |
               (static_cast<uint32_t>(ch1Bytes[off + 3U])))
            : kDsdSilence;
        const size_t dstOff = static_cast<size_t>(i) * 2U;
        dstInterleaved[dstOff]      = w0;
        dstInterleaved[dstOff + 1U] = w1;
    }
}

void PackDsdU32Le_Scalar(uint32_t* dstInterleaved,
                         const uint8_t* ch0Bytes,
                         const uint8_t* ch1Bytes,
                         uint32_t word32Frames) noexcept
{
    if (dstInterleaved == nullptr || word32Frames == 0U) {
        return;
    }

    constexpr uint32_t kDsdSilence = 0x69696969U;
    for (uint32_t i = 0; i < word32Frames; ++i) {
        const size_t off = static_cast<size_t>(i) * 4U;
        const uint32_t w0 = (ch0Bytes != nullptr)
            ? ((static_cast<uint32_t>(ch0Bytes[off + 0U]))       |
               (static_cast<uint32_t>(ch0Bytes[off + 1U]) << 8)  |
               (static_cast<uint32_t>(ch0Bytes[off + 2U]) << 16) |
               (static_cast<uint32_t>(ch0Bytes[off + 3U]) << 24))
            : kDsdSilence;
        const uint32_t w1 = (ch1Bytes != nullptr)
            ? ((static_cast<uint32_t>(ch1Bytes[off + 0U]))       |
               (static_cast<uint32_t>(ch1Bytes[off + 1U]) << 8)  |
               (static_cast<uint32_t>(ch1Bytes[off + 2U]) << 16) |
               (static_cast<uint32_t>(ch1Bytes[off + 3U]) << 24))
            : kDsdSilence;
        const size_t dstOff = static_cast<size_t>(i) * 2U;
        dstInterleaved[dstOff]      = w0;
        dstInterleaved[dstOff + 1U] = w1;
    }
}

} // namespace nuddc::asio
