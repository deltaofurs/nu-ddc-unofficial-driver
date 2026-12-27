cmake_minimum_required(VERSION 3.21)
cmake_policy(SET CMP0091 NEW)

project(nu_ddc_unofficial_driver
    VERSION 1.2.2.0
    DESCRIPTION "NU-DDC Unofficial Minimal User-Space Components (Low-Latency Audio DLL, CLI, Unit Tests)"
    LANGUAGES C CXX
)

# Statically link MSVC runtime (/MT) in Release so end-users do not need VC++ Redistributable (x64/x86).
if(MSVC AND NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(NOT WIN32)
    message(FATAL_ERROR "This project targets Windows only.")
endif()

if(NOT MSVC)
    message(WARNING "MSVC toolchain is strongly recommended (required for 32-bit IASIO __thiscall ABI compatibility).")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Place all user-space executables and DLLs in a predictable per-config bin directory.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

option(NUDDC_BUILD_ASIO  "Build thin ASIO 2.2 COM DLL (x64 or Win32/x86)" ON)
option(NUDDC_BUILD_CTL   "Build nuddc-ctl live tuning CLI (x64)"          ON)
option(NUDDC_BUILD_TESTS "Build user-space unit tests (x64)"              ON)

set(NUDDC_ASIO_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/asio/third_party/asiosdk"
    CACHE PATH "Path to unpacked Steinberg ASIO SDK (GPLv3)")

if(NUDDC_BUILD_TESTS)
    enable_testing()
endif()

if(NUDDC_BUILD_ASIO)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/asio/CMakeLists.txt")
        if(NOT EXISTS "${NUDDC_ASIO_SDK_DIR}/common/iasiodrv.h")
            message(FATAL_ERROR
                "Steinberg ASIO SDK not found at '${NUDDC_ASIO_SDK_DIR}'. "
                "Expected '${NUDDC_ASIO_SDK_DIR}/common/iasiodrv.h'. "
                "Download the official Steinberg ASIO SDK (GPLv3) from https://www.steinberg.net/asiosdk "
                "and unpack it into asio/third_party/asiosdk/ or pass -DNUDDC_ASIO_SDK_DIR=<path>.")
        endif()
        add_subdirectory(asio)
    else()
        message(STATUS "Skipping asio/: asio/CMakeLists.txt not found yet.")
    endif()
endif()

if(NUDDC_BUILD_CTL)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ctl/CMakeLists.txt")
        add_subdirectory(ctl)
    else()
        message(STATUS "Skipping ctl/: ctl/CMakeLists.txt not found yet.")
    endif()
endif()

if(NUDDC_BUILD_TESTS)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
        add_subdirectory(tests)
    else()
        message(STATUS "Skipping tests/: tests/CMakeLists.txt not found yet.")
    endif()
endif()
