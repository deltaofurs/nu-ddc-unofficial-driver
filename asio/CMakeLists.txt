cmake_minimum_required(VERSION 3.21)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_policy(SET CMP0091 NEW)
    project(nuddc_asio_standalone
        VERSION 1.2.8.0
        DESCRIPTION "NU-DDC Unofficial Minimal Low-Latency Audio COM DLL"
        LANGUAGES CXX
    )
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    if(MSVC AND NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
endif()

if(NOT WIN32)
    message(FATAL_ERROR "nuddc_asio targets Windows (x64 / Win32) only.")
endif()

if(NOT DEFINED NUDDC_ASIO_SDK_DIR)
    set(NUDDC_ASIO_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/asiosdk"
        CACHE PATH "Path to unpacked Steinberg ASIO SDK (GPLv3)")
endif()

if(NOT EXISTS "${NUDDC_ASIO_SDK_DIR}/common/iasiodrv.h")
    message(FATAL_ERROR
        "Steinberg ASIO SDK header not found: '${NUDDC_ASIO_SDK_DIR}/common/iasiodrv.h'. "
        "Unpack the official Steinberg ASIO SDK (GPLv3) into asio/third_party/asiosdk/ "
        "or set NUDDC_ASIO_SDK_DIR.")
endif()

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(NUDDC_ASIO_OUTPUT_NAME "nuddc_asio64")
    set(NUDDC_ASIO_DEF_FILE    "${CMAKE_CURRENT_SOURCE_DIR}/exports_x64.def")
elseif(CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(NUDDC_ASIO_OUTPUT_NAME "nuddc_asio32")
    set(NUDDC_ASIO_DEF_FILE    "${CMAKE_CURRENT_SOURCE_DIR}/exports_x86.def")
else()
    message(FATAL_ERROR "Unsupported pointer size: ${CMAKE_SIZEOF_VOID_P}")
endif()

set(NUDDC_ASIO_COLD_COM_SOURCES
    dllmain.cpp
    class_factory.cpp
    nuddc_asio.cpp
)

set(NUDDC_ASIO_HOT_BASELINE_SOURCES
    interleave_simd.cpp
    mmcss_thread.cpp
)

set(NUDDC_ASIO_BASELINE_SOURCES
    ${NUDDC_ASIO_COLD_COM_SOURCES}
    ${NUDDC_ASIO_HOT_BASELINE_SOURCES}
)

add_library(nuddc_asio SHARED
    ${NUDDC_ASIO_BASELINE_SOURCES}
    class_factory.h
    nuddc_asio.h
    interleave_simd.h
    interleave_avx2.cpp
    mmcss_thread.h
    nuddc_asio.rc
    "${NUDDC_ASIO_DEF_FILE}"
)

set_target_properties(nuddc_asio PROPERTIES
    OUTPUT_NAME           "${NUDDC_ASIO_OUTPUT_NAME}"
    PREFIX                ""
    CXX_STANDARD          17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS        OFF
)

target_include_directories(nuddc_asio
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../include"
    SYSTEM PRIVATE
        "${NUDDC_ASIO_SDK_DIR}/common"
)

target_compile_definitions(nuddc_asio
    PRIVATE
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _WIN32_WINNT=0x0A00
        NTDDI_VERSION=0x0A000008
        NUDDC_ASIO_DLL_BUILD=1
)

if(MSVC)
    # Remove default /EHsc in this directory scope (ASIO DLL uses zero C++ exceptions
    # and zero STL containers; avoids emitting __CxxFrameHandler4 / VCRUNTIME140_1.dll).
    string(REGEX REPLACE "/EH[a-zA-Z0-9_-]*" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    # Strip default /O2 /O1 and /Ob* from per-config CXX flags in this directory scope so per-TU
    # /O1 /Ob2 (cold COM TUs) vs /O2 /Ob2 (hot RT/SIMD TUs) never triggers MSVC D9025 warnings
    # and /Ob1 can never combine with /GL (which breaks std::_Atomic_* inlining across LTCG).
    foreach(_nuddc_cfg RELEASE RELWITHDEBINFO MINSIZEREL)
        string(REGEX REPLACE "(^| )/O[12dx]( |$)" " " CMAKE_CXX_FLAGS_${_nuddc_cfg} "${CMAKE_CXX_FLAGS_${_nuddc_cfg}}")
        string(REGEX REPLACE "(^| )/Ob[0123]( |$)" " " CMAKE_CXX_FLAGS_${_nuddc_cfg} "${CMAKE_CXX_FLAGS_${_nuddc_cfg}}")
    endforeach()

    # All non-AVX2 translation units use MSVC default SSE2 baseline (both x64 and x86)
    # so the DLL loads safely on non-AVX2 hosts and dispatches via runtime CPUID.
    # Selective /GL is enabled ONLY on baseline SSE2 TUs in Release; interleave_avx2.cpp
    # stays native COFF (no /GL) with /arch:AVX2 so LTCG cannot bleed VEX instructions.
    target_compile_definitions(nuddc_asio PRIVATE _HAS_EXCEPTIONS=0)
    target_compile_options(nuddc_asio
        PRIVATE
            /W4
            /WX
            /permissive-
            /utf-8
            /external:W0
            /EHs-c-
            /GR-
            /d1trimfile:${CMAKE_CURRENT_SOURCE_DIR}/..
            $<$<NOT:$<CONFIG:Debug>>:/Oi;/Gy;/Gw;/GF;/volatileMetadata->
            $<$<CONFIG:Release>:/Zi>
    )

    # Cold COM / lifecycle TUs: /O1 /Ob2 size optimization (+ /GL in Release; NEVER /Ob1 + /GL).
    # Hot getSamplePosition() / outputReady() override locally with #pragma optimize("t", on).
    set_source_files_properties(${NUDDC_ASIO_COLD_COM_SOURCES}
        PROPERTIES
            COMPILE_OPTIONS "$<$<NOT:$<CONFIG:Debug>>:/O1>;$<$<NOT:$<CONFIG:Debug>>:/Ob2>;$<$<CONFIG:Release>:/GL>"
    )

    # Hot real-time worker & SSE2/0-SIMD interleave TUs: strict /O2 /Ob2 speed (+ /GL in Release).
    set_source_files_properties(${NUDDC_ASIO_HOT_BASELINE_SOURCES}
        PROPERTIES
            COMPILE_OPTIONS "$<$<NOT:$<CONFIG:Debug>>:/O2>;$<$<NOT:$<CONFIG:Debug>>:/Ob2>;$<$<CONFIG:Release>:/GL>"
    )

    # Enable AVX2 + /O2 /Ob2 code generation ONLY for the dedicated AVX2 interleave kernel TU
    # (strictly WITHOUT /GL so LTCG links it as isolated native COFF).
    set_source_files_properties(interleave_avx2.cpp
        PROPERTIES
            COMPILE_OPTIONS "/arch:AVX2;$<$<NOT:$<CONFIG:Debug>>:/O2>;$<$<NOT:$<CONFIG:Debug>>:/Ob2>"
    )

    target_link_options(nuddc_asio
        PRIVATE
            $<$<CONFIG:Release>:/DEBUG;/OPT:REF;/OPT:ICF=8;/LTCG;/PDBALTPATH:${NUDDC_ASIO_OUTPUT_NAME}.pdb;/EMITVOLATILEMETADATA:NO>
    )

    # x64-only CET Shadow Stack compatibility (never pass on x86; generic CPU tuning for Intel & AMD).
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        target_link_options(nuddc_asio
            PRIVATE
                $<$<CONFIG:Release>:/CETCOMPAT>
        )
    endif()
else()
    message(WARNING "Non-MSVC toolchain detected: 32-bit IASIO __thiscall ABI requires MSVC.")
    target_compile_options(nuddc_asio
        PRIVATE
            -Wall -Wextra -Werror
    )
    set_source_files_properties(interleave_avx2.cpp
        PROPERTIES
            COMPILE_OPTIONS "-mavx2"
    )
endif()

# Note: winmm is intentionally NOT linked (timeBeginPeriod is never used).
# setupapi is intentionally NOT linked (cfgmgr32.dll is loaded dynamically via
# LoadLibraryExW(LOAD_LIBRARY_SEARCH_SYSTEM32) during device enumeration only).
target_link_libraries(nuddc_asio
    PRIVATE
        avrt
        advapi32
        uuid
)
