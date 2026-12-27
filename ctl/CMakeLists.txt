if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.21)
    cmake_policy(SET CMP0091 NEW)
    project(nuddc_ctl
        VERSION 1.2.1.0
        DESCRIPTION "NU-DDC Unofficial Driver Control and Diagnostics CLI"
        LANGUAGES CXX
    )
    if(MSVC AND NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
endif()

add_executable(nuddc-ctl
    main.cpp
    ctl_core.h
    ctl_core.cpp
    nuddc_ctl.rc
)

target_compile_features(nuddc-ctl PRIVATE cxx_std_17)

target_include_directories(nuddc-ctl PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../include"
)

target_compile_definitions(nuddc-ctl PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(MSVC)
    # CLI uses zero C++ exceptions; disabling EH + replacing default /O2 /Ob2 with /O1 /Ob1
    # + /GL /LTCG /OPT:REF /OPT:ICF cuts binary footprint dramatically with zero runtime trade-offs.
    string(REGEX REPLACE "/EH[a-zA-Z0-9_-]*" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    string(REGEX REPLACE "/O[12bdgisxy]+" "" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
    target_compile_definitions(nuddc-ctl PRIVATE _HAS_EXCEPTIONS=0)
    target_compile_options(nuddc-ctl PRIVATE
        /W4
        /WX
        /permissive-
        /utf-8
        /EHs-c-
        /GR-
        /d1trimfile:${CMAKE_CURRENT_SOURCE_DIR}/..
        $<$<NOT:$<CONFIG:Debug>>:/O1;/Ob1;/Oi;/Gy;/Gw;/GF;/GL>
    )
    target_link_options(nuddc-ctl PRIVATE
        $<$<CONFIG:Release>:/LTCG;/OPT:REF;/OPT:ICF;/PDBALTPATH:%_PDB%>
    )
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        target_link_options(nuddc-ctl PRIVATE
            /CETCOMPAT
        )
    endif()
endif()

target_link_libraries(nuddc-ctl PRIVATE
    setupapi
    cfgmgr32
    advapi32
)

set_target_properties(nuddc-ctl PROPERTIES
    OUTPUT_NAME "nuddc-ctl"
)
