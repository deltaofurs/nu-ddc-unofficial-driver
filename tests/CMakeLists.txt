if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.20)
    project(nuddc_tests LANGUAGES CXX)
    enable_testing()
endif()

function(nuddc_add_unit_test target_name source_file ctest_name)
    add_executable(${target_name}
        ${source_file}
        test_framework.h
    )
    target_compile_features(${target_name} PRIVATE cxx_std_17)
    target_include_directories(${target_name} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../include"
        "${CMAKE_CURRENT_SOURCE_DIR}/../driver"
    )
    target_compile_definitions(${target_name} PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
    if(MSVC)
        target_compile_options(${target_name} PRIVATE
            /W4
            /WX
            /permissive-
            /utf-8
        )
    endif()
    add_test(NAME ${ctest_name} COMMAND ${target_name})
endfunction()

nuddc_add_unit_test(test_abi_layout test_abi_layout.cpp nuddc_abi_layout)
nuddc_add_unit_test(test_pacing     test_pacing.cpp     nuddc_pacing)
nuddc_add_unit_test(test_uac2_desc  test_uac2_desc.cpp  nuddc_uac2_desc)
nuddc_add_unit_test(test_spsc_ring  test_spsc_ring.cpp  nuddc_spsc_ring)

# Production ASIO SIMD + MMCSS thread core regression suite
if(NOT DEFINED NUDDC_ASIO_SDK_DIR)
    set(NUDDC_ASIO_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../asio/third_party/asiosdk"
        CACHE PATH "Path to unpacked Steinberg ASIO SDK (GPLv3)")
endif()

if(EXISTS "${NUDDC_ASIO_SDK_DIR}/common/asio.h")
    add_executable(test_asio_core
        test_asio_core.cpp
        test_framework.h
        ../asio/interleave_simd.cpp
        ../asio/interleave_avx2.cpp
        ../asio/mmcss_thread.cpp
    )
    target_compile_features(test_asio_core PRIVATE cxx_std_17)
    target_include_directories(test_asio_core
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include"
            "${CMAKE_CURRENT_SOURCE_DIR}/../asio"
        SYSTEM PRIVATE
            "${NUDDC_ASIO_SDK_DIR}/common"
    )
    target_compile_definitions(test_asio_core PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
        _WIN32_WINNT=0x0A00
    )
    if(MSVC)
        target_compile_options(test_asio_core PRIVATE
            /W4
            /WX
            /permissive-
            /utf-8
            /external:W0
        )
        set_source_files_properties(../asio/interleave_avx2.cpp
            PROPERTIES
                COMPILE_OPTIONS "/arch:AVX2"
        )
    endif()
    target_link_libraries(test_asio_core PRIVATE avrt advapi32)
    add_test(NAME nuddc_asio_core COMMAND test_asio_core)
endif()

# Production CLI control / parser / formatting / cleanup-guard regression suite
add_executable(test_ctl_core
    test_ctl_core.cpp
    test_framework.h
    ../ctl/ctl_core.cpp
)
target_compile_features(test_ctl_core PRIVATE cxx_std_17)
target_include_directories(test_ctl_core PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ctl"
)
target_compile_definitions(test_ctl_core PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)
if(MSVC)
    target_compile_options(test_ctl_core PRIVATE
        /W4
        /WX
        /permissive-
        /utf-8
    )
endif()
target_link_libraries(test_ctl_core PRIVATE cfgmgr32 advapi32)
add_test(NAME nuddc_ctl_core COMMAND test_ctl_core)
